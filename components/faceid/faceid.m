/*
 * Software Face ID for HackiOS: libdarwin-faceid.dylib, injected into SpringBoard and Settings
 * (Preferences) via etc/inject.conf, backed by /darwin/bin/faceunlockd (components/faceid/faceunlockd.m,
 * launchd job com.darwin.faceunlockd). Ported from melvincarroz/ios-hyper and adapted for both
 * iPadOS/iOS 18 (PreferencesUI: PSUIBiometricController / PSUIPearlPasscodeController) and
 * iOS 26/27 (PasscodeAndBiometricsSettings: PABSBiometricController / PABSPearlPasscodeController).
 *
 * Security model:
 *  - Lock screen unlock only (no identification, login, or Apple Pay).
 *  - SpringBoard sees a software BKDevicePearl stand-in backed by faceunlockd, driving native
 *    Lock Screen padlock (CSProudLockViewController) and swipe-up Face ID animations
 *    (SBUIPasscodeBiometricAuthenticationView). Unlock goes solely through libdarwin-passcode's
 *    EnablePasscodeBioUnlock (with EnablePasscodeUnlockByFace fallback) after faceunlockd answers MATCH.
 *  - libdarwin-passcode refuses face unlock until the passcode has been entered once since
 *    SpringBoard started (matching iOS "Passcode is required after restart").
 *  - Face embeddings stay inside faceunlockd (root, 0600).
 *
 * Console lines: "darwin-faceid: ...".
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <mach-o/dyld.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <notify.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCKET_PATH     "/var/run/com.darwin.faceunlockd.sock"
#define SCAN_MS         4000
#define UI_PREFS        @"/var/mobile/Library/Preferences/com.darwin.faceunlock.ui.plist"
#define UI_CHANGED      "com.darwin.faceunlock.ui-changed"
#define IDENTITY_UUID   @"2E1C2B6A-6F3B-4D7E-9C55-FACE0000F1D0"
#define TWEAK_LEGACY    "/var/jb/usr/lib/TweakInject/EnableFaceID.dylib"

/* Selectors sent to runtime-loaded BiometricKit classes (so ARC handles ownership properly). */
@protocol DarwinFaceRuntime
- (instancetype)initWithDevice:(id)device;
- (instancetype)initWithPresenceState:(BOOL)state;
- (instancetype)initWithPercents:(long long)percents;
- (instancetype)initWithDictionary:(NSDictionary *)d effective:(BOOL)effective;
@end

static BOOL in_sb, in_prefs;

static void
say(const char *fmt, ...)
{
	static int said;
	char line[320];
	int n = snprintf(line, sizeof(line), "darwin-faceid: %s: ", in_sb ? "SpringBoard" : "Settings");
	va_list ap;

	if (said++ > 600) {
		return;
	}
	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* ---- runtime hooks ------------------------------------------------------------------------------------------------------ */

static int hooks_done, hooks_missing;

static BOOL
replace(Class cls, const char *name, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		hooks_missing++;
		say("NOT FOUND: %c[%s %s]: left alone", cls != Nil && class_isMetaClass(cls) ? '+' : '-',
		    cls != Nil ? class_getName(cls) : "?", name);
		return NO;
	}
	IMP old = method_getImplementation(m);
	if (orig != NULL) {
		*orig = old;
	}
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	hooks_done++;
	return YES;
}

static BOOL
replace_class(Class cls, const char *name, IMP mine, IMP *orig)
{
	return replace(cls != Nil ? object_getClass(cls) : Nil, name, mine, orig);
}

/* ---- engine IPC (faceunlockd) ------------------------------------------------------------------------------------------- */

static int
engine_connect(void)
{
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };

	strlcpy(a.sun_path, SOCKET_PATH, sizeof(a.sun_path));
	if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
		int on = 1;
		setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
		return s;
	}
	if (s >= 0) {
		close(s);
	}
	return -1;
}

static NSString *
engine_line(int s)
{
	char buf[128];
	size_t n = 0;

	while (n < sizeof(buf) - 1) {
		ssize_t r = recv(s, buf + n, 1, 0);
		if (r <= 0) {
			if (!n) {
				return nil;
			}
			break;
		}
		if (buf[n] == '\n') {
			break;
		}
		n++;
	}
	return [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
}

static NSString *
engine_ask(NSString *request)
{
	int s = engine_connect();
	if (s < 0) {
		return nil;
	}
	struct timeval tv = { .tv_sec = 3 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	NSString *line = [request stringByAppendingString:@"\n"];
	send(s, line.UTF8String, strlen(line.UTF8String), 0);
	NSString *answer = engine_line(s);
	close(s);
	return answer;
}

static volatile int enrolling;
static int enrolled_known = -1;
static CFAbsoluteTime enrolled_asked;

static void
enrolled_forget(void)
{
	enrolled_known = -1;
}

static BOOL
engine_enrolled(void)
{
	if (enrolling && enrolled_known >= 0) {
		return enrolled_known;
	}
	if (enrolled_known >= 0 && CFAbsoluteTimeGetCurrent() - enrolled_asked < 2) {
		return enrolled_known;
	}
	unsigned long n = 0;
	double th = 0;
	NSString *st = engine_ask(@"STATUS");
	if (!st) {
		return enrolled_known > 0;
	}
	enrolled_known = sscanf(st.UTF8String, "STATUS %lu %lf", &n, &th) == 2 && n > 0;
	enrolled_asked = CFAbsoluteTimeGetCurrent();
	return enrolled_known;
}

static NSUserDefaults *
ui_prefs(void)
{
	static NSUserDefaults *d;
	if (!d) {
		d = [[NSUserDefaults alloc] initWithSuiteName:UI_PREFS];
		[d registerDefaults:@{ @"unlockEnabled": @NO, @"purchasesEnabled": @NO, @"autofillEnabled": @NO,
		    @"attentionDetectionEnabled": @YES }];
	}
	return d;
}

/* =========================================== SpringBoard ================================================================= */

static id standin;
static id the_identity(void);

static BOOL (*ep_is_locked)(void);
static BOOL (*ep_face_allowed)(void);
static BOOL (*ep_bio_unlock)(void);
static BOOL (*ep_unlock_by_face)(BOOL open_now);

static BOOL
find_passcode(void)
{
	if (!ep_is_locked) {
		ep_is_locked = (BOOL (*)(void))dlsym(RTLD_DEFAULT, "EnablePasscodeIsLocked");
		ep_face_allowed = (BOOL (*)(void))dlsym(RTLD_DEFAULT, "EnablePasscodeFaceAllowed");
		ep_bio_unlock = (BOOL (*)(void))dlsym(RTLD_DEFAULT, "EnablePasscodeBioUnlock");
		ep_unlock_by_face = (BOOL (*)(BOOL))dlsym(RTLD_DEFAULT, "EnablePasscodeUnlockByFace");
	}
	return ep_is_locked && ep_unlock_by_face;
}

static BOOL
engine_enrolled_sb(void)
{
	if (engine_enrolled()) {
		return YES;
	}
	/* Before faceunlockd binds its socket at early boot, fall back to the saved enrolment timestamp. */
	if (enrolled_known < 0) {
		return [ui_prefs() objectForKey:@"enrolledAt"] != nil;
	}
	return NO;
}

static BOOL
sb_face_enabled(void)
{
	return engine_enrolled_sb() && [ui_prefs() boolForKey:@"unlockEnabled"];
}

/* ---- Native BiometricKit match / presence operations for SpringBoard ---- */

static dispatch_queue_t
op_queue(id op)
{
	SEL s = sel_registerName("dispatchQueue");
	if ([op respondsToSelector:s]) {
		dispatch_queue_t q = ((dispatch_queue_t (*)(id, SEL))objc_msgSend)(op, s);
		if (q) {
			return q;
		}
	}
	return dispatch_get_main_queue();
}

static id
op_delegate(id op)
{
	SEL s = sel_registerName("delegate");
	return [op respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(op, s) : nil;
}

static void
op_change_state(id op, long long st)
{
	SEL s = sel_registerName("changeState:");
	if ([op respondsToSelector:s]) {
		((void (*)(id, SEL, long long))objc_msgSend)(op, s, st);
	}
}

static NSMutableOrderedSet *active_match_ops;
static NSHashTable *active_presence_ops;
static int scan_fd = -1;
static unsigned scan_number;
static BOOL scan_face_visible;
static __weak id sb_bki;

static void
sb_cancel_scan(void)
{
	if (scan_fd >= 0) {
		shutdown(scan_fd, SHUT_RDWR);
		scan_fd = -1;
	}
	scan_face_visible = NO;
}

static void
sb_deliver_presence_op(id op, BOOL present)
{
	id del = op_delegate(op);
	SEL s = sel_registerName("operation:presenceStateChanged:");
	if (!del || ![del respondsToSelector:s]) {
		return;
	}
	dispatch_async(op_queue(op), ^{
		((void (*)(id, SEL, id, BOOL))objc_msgSend)(del, s, op, present);
	});
}

static id
make_match_result(BOOL matched)
{
	Class C = objc_getClass("BKMatchPearlResultInfo") ?: objc_getClass("BKMatchResultInfo");
	if (!C) {
		return nil;
	}
	id info = [[C alloc] init];
	@try {
		[info setValue:(matched ? the_identity() : nil) forKey:@"identity"];
		[info setValue:@1 forKey:@"lockoutState"];    /* BKLockoutStateUnlocked */
		[info setValue:@(matched) forKey:@"unlocked"];
	} @catch (NSException *e) {
		say("match: result info failed: %s", e.reason.UTF8String ?: "?");
	}
	return info;
}

static BOOL
sb_is_matching_enabled(void)
{
	Class R = objc_getClass("SBUIBiometricResource");
	SEL sh = sel_registerName("sharedInstance");
	SEL en = sel_registerName("isMatchingEnabled");
	if (!R || ![R respondsToSelector:sh]) {
		return NO;
	}
	id res = ((id (*)(id, SEL))objc_msgSend)(R, sh);
	return res && [res respondsToSelector:en] && ((BOOL (*)(id, SEL))objc_msgSend)(res, en);
}

static void
sb_scan_finished(unsigned number, NSString *answer)
{
	if (number != scan_number) {
		return;
	}
	scan_fd = -1;
	scan_face_visible = NO;
	NSArray *ops = active_match_ops.array.copy ?: @[];
	[active_match_ops removeAllObjects];
	id primary = ops.firstObject;

	say("scan %u: %s (ops=%lu)", number, answer.UTF8String ?: "(cancelled)", (unsigned long)ops.count);
	if (!answer || !primary) {
		for (id op in ops) {
			op_change_state(op, 5);
		}
		return;
	}

	if ([answer hasPrefix:@"MATCH "] && find_passcode() && ep_is_locked()) {
		id info = make_match_result(YES);
		id del = op_delegate(primary);
		SEL ms = sel_registerName("matchOperation:matchedWithResult:");
		dispatch_queue_t q = op_queue(primary);
		if (info && del && [del respondsToSelector:ms]) {
			dispatch_async(q, ^{
				((void (*)(id, SEL, id, id))objc_msgSend)(del, ms, primary, info);
			});
		}
		/*
		 * Queue bio-unlock strictly after matchedWithResult: has been enqueued onto the main queue
		 * by _SBUIBiometricKitInterface, while SBUIBiometricResource.isMatchingEnabled is still YES
		 * (otherwise _updateHandlersForEvent:4 immediately relocks the device).
		 */
		dispatch_async(q, ^{
			dispatch_async(dispatch_get_main_queue(), ^{
				if (!find_passcode() || !ep_is_locked()) {
					return;
				}
				BOOL matching = sb_is_matching_enabled();
				BOOL ok = NO;
				if (matching && ep_bio_unlock) {
					ok = ep_bio_unlock();
					say("bio unlock triggered: %d (isMatchingEnabled=%d)", ok, matching);
				} else {
					ok = ep_unlock_by_face(NO);
					say("fallback face unlock: %d (isMatchingEnabled=%d)", ok, matching);
				}
				for (id op in ops) {
					op_change_state(op, 5);
				}
			});
		});
		return;
	}

	if ([answer hasPrefix:@"NOMATCH"]) {
		id info = make_match_result(NO);
		id del = op_delegate(primary);
		SEL ms = sel_registerName("matchOperation:matchedWithResult:");
		dispatch_queue_t q = op_queue(primary);
		if (info && del && [del respondsToSelector:ms]) {
			dispatch_async(q, ^{
				((void (*)(id, SEL, id, id))objc_msgSend)(del, ms, primary, info);
			});
		}
		/*
		 * Order changeState:5 after matchedWithResult: on q so _SBUIBiometricKitInterface's tracker
		 * has already moved to state 3 (Failed) and does not also emit Event 15 (MatchTimedOut).
		 */
		dispatch_async(q, ^{
			for (id op in ops) {
				op_change_state(op, 5);
			}
		});
		return;
	}

	if ([answer hasPrefix:@"NOFACE"]) {
		/*
		 * Leaving tracker in state 1 (Matching) and moving primary op to state 5 (OnHold) causes
		 * _SBUIBiometricKitInterface to emit Event 15 (MatchTimedOut), transitioning the swipe-up
		 * Face ID screen cleanly to the PIN keypad when active.
		 */
		op_change_state(primary, 5);
		for (NSUInteger i = 1; i < ops.count; i++) {
			op_change_state(ops[i], 5);
		}
		return;
	}

	/* NOTENROLLED / ERROR: put ops on hold cleanly. */
	for (id op in ops) {
		op_change_state(op, 5);
	}
}

static void
sb_match_begin(id op, const char *why)
{
	if (!op) {
		return;
	}
	if (!active_match_ops) {
		active_match_ops = [NSMutableOrderedSet orderedSet];
	}
	if (!find_passcode() || !ep_is_locked()) {
		say("match %s: skipped (not locked)", why);
		op_change_state(op, 5);
		return;
	}
	if (ep_face_allowed && !ep_face_allowed()) {
		say("match %s: skipped (passcode required after restart)", why);
		op_change_state(op, 2);
		op_change_state(op, 5);
		return;
	}
	if (!sb_face_enabled()) {
		say("match %s: skipped (Face ID disabled or not enrolled)", why);
		op_change_state(op, 5);
		return;
	}
	[active_match_ops addObject:op];
	op_change_state(op, 2);    /* BKOperationStateRunning -> Event 12 (MatchStarted) */
	if (scan_fd >= 0) {
		say("match %s: joined active scan %u (ops=%lu)", why, scan_number, (unsigned long)active_match_ops.count);
		if (scan_face_visible) {
			sb_deliver_presence_op(op, YES);
		}
		return;
	}
	int s = engine_connect();
	if (s < 0) {
		say("match %s: no face engine (%s)", why, SOCKET_PATH);
		[active_match_ops removeObject:op];
		op_change_state(op, 5);
		return;
	}
	scan_fd = s;
	scan_face_visible = NO;
	unsigned number = ++scan_number;
	say("match %s: scan %u started (ops=%lu)", why, number, (unsigned long)active_match_ops.count);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
		char req[48];
		int n = snprintf(req, sizeof(req), "SCAN %d FACES\n", SCAN_MS);
		NSString *final_answer = nil;
		if (send(s, req, (size_t)n, 0) == n) {
			for (;;) {
				NSString *line = engine_line(s);
				if (!line) {
					break;
				}
				if ([line hasPrefix:@"FACE "] && line.length >= 6) {
					BOOL vis = [line characterAtIndex:5] == '1';
					dispatch_async(dispatch_get_main_queue(), ^{
						if (number != scan_number) {
							return;
						}
						scan_face_visible = vis;
						id primary = active_match_ops.firstObject;
						if (primary) {
							sb_deliver_presence_op(primary, vis);
						}
					});
					continue;
				}
				final_answer = line;
				break;
			}
		}
		close(s);
		dispatch_async(dispatch_get_main_queue(), ^{
			sb_scan_finished(number, final_answer);
		});
	});
}

static void
sb_match_cancel(id op)
{
	if (!op) {
		return;
	}
	BOOL was_active = [active_match_ops containsObject:op];
	[active_match_ops removeObject:op];
	if (was_active && active_match_ops.count == 0) {
		sb_cancel_scan();
	}
	op_change_state(op, 4);    /* BKOperationStateFinished */
	id del = op_delegate(op);
	SEL fin = sel_registerName("operation:finishedWithReason:");
	if (del && [del respondsToSelector:fin]) {
		dispatch_async(op_queue(op), ^{
			((void (*)(id, SEL, id, long long))objc_msgSend)(del, fin, op, 2);    /* BKOperationEndReasonCancelled */
		});
	}
}

static void
match_start_reply(id self, SEL _cmd, void (^reply)(BOOL, NSError *))
{
	(void)_cmd;
	if (reply) {
		void (^copy)(BOOL, NSError *) = [reply copy];
		dispatch_async(op_queue(self), ^{ copy(YES, nil); });
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		sb_match_begin(self, "startWithReply");
	});
}

static BOOL
match_start_err(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	if (e) {
		*e = nil;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		sb_match_begin(self, "startWithError");
	});
	return YES;
}

static BOOL
match_start_new(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	if (e) {
		*e = nil;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		sb_match_begin(self, "retry");
	});
	return YES;
}

static BOOL
match_bool_ok(id self, SEL _cmd, BOOL flag, NSError *__autoreleasing *e)
{
	(void)self; (void)_cmd; (void)flag;
	if (e) {
		*e = nil;
	}
	return YES;
}

static void
match_cancel(id self, SEL _cmd)
{
	(void)_cmd;
	dispatch_async(dispatch_get_main_queue(), ^{
		sb_match_cancel(self);
	});
}

static BOOL
make_match_class(Class base)
{
	if (objc_getClass("DarwinFaceMatchOperation")) {
		return YES;
	}
	Class c = objc_allocateClassPair(base, "DarwinFaceMatchOperation", 0);
	if (c == Nil) {
		return NO;
	}
	struct { const char *sel; IMP imp; } m[] = {
		{ "startWithReply:", (IMP)match_start_reply },
		{ "startWithError:", (IMP)match_start_err },
		{ "startNewMatchAttemptWithError:", (IMP)match_start_new },
		{ "enableAutoRetry:error:", (IMP)match_bool_ok },
		{ "pauseFaceDetectTimer:error:", (IMP)match_bool_ok },
		{ "cancel", (IMP)match_cancel },
	};
	int added = 0;
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		Method sup = class_getInstanceMethod(base, sel_registerName(m[i].sel));
		if (sup == NULL) {
			say("NOT FOUND: -[%s %s]", class_getName(base), m[i].sel);
			continue;
		}
		added += class_addMethod(c, sel_registerName(m[i].sel), m[i].imp, method_getTypeEncoding(sup));
	}
	objc_registerClassPair(c);
	say("match operation DarwinFaceMatchOperation (subclass of %s): %d of 6 methods", class_getName(base), added);
	return YES;
}

static void
pres_start_reply(id self, SEL _cmd, void (^reply)(BOOL, NSError *))
{
	(void)_cmd;
	if (reply) {
		void (^copy)(BOOL, NSError *) = [reply copy];
		dispatch_async(op_queue(self), ^{ copy(YES, nil); });
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		if (!active_presence_ops) {
			active_presence_ops = [NSHashTable weakObjectsHashTable];
		}
		[active_presence_ops addObject:self];
	});
}

static BOOL
pres_start_err(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	if (e) {
		*e = nil;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		if (!active_presence_ops) {
			active_presence_ops = [NSHashTable weakObjectsHashTable];
		}
		[active_presence_ops addObject:self];
	});
	return YES;
}

static void
pres_cancel(id self, SEL _cmd)
{
	(void)_cmd;
	dispatch_async(dispatch_get_main_queue(), ^{
		[active_presence_ops removeObject:self];
		id del = op_delegate(self);
		SEL fin = sel_registerName("operation:finishedWithReason:");
		if (del && [del respondsToSelector:fin]) {
			dispatch_async(op_queue(self), ^{
				((void (*)(id, SEL, id, long long))objc_msgSend)(del, fin, self, 2);
			});
		}
	});
}

static BOOL
make_presence_class(Class base)
{
	if (objc_getClass("DarwinFacePresenceOperation")) {
		return YES;
	}
	Class c = objc_allocateClassPair(base, "DarwinFacePresenceOperation", 0);
	if (c == Nil) {
		return NO;
	}
	struct { const char *sel; IMP imp; } m[] = {
		{ "startWithReply:", (IMP)pres_start_reply },
		{ "startWithError:", (IMP)pres_start_err },
		{ "cancel", (IMP)pres_cancel },
	};
	int added = 0;
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		Method sup = class_getInstanceMethod(base, sel_registerName(m[i].sel));
		if (sup == NULL) {
			say("NOT FOUND: -[%s %s]", class_getName(base), m[i].sel);
			continue;
		}
		added += class_addMethod(c, sel_registerName(m[i].sel), m[i].imp, method_getTypeEncoding(sup));
	}
	objc_registerClassPair(c);
	say("presence operation DarwinFacePresenceOperation (subclass of %s): %d of 3 methods", class_getName(base), added);
	return YES;
}

static void
sb_sync_enrollment(const char *why)
{
	enrolled_forget();
	[ui_prefs() synchronize];
	BOOL en = sb_face_enabled();
	id bki = sb_bki;
	if (bki) {
		id del = [bki respondsToSelector:@selector(delegate)] ? ((id (*)(id, SEL))objc_msgSend)(bki, @selector(delegate)) : nil;
		SEL s = sel_registerName("biometricKitInterface:enrolledIdentitiesDidChange:");
		if (del && [del respondsToSelector:s]) {
			((void (*)(id, SEL, id, BOOL))objc_msgSend)(del, s, bki, en);
		}
	}
	Class R = objc_getClass("SBUIBiometricResource");
	id res = [R respondsToSelector:@selector(sharedInstance)] ? ((id (*)(id, SEL))objc_msgSend)(R, @selector(sharedInstance)) : nil;
	if (res) {
		BOOL pearl = [res respondsToSelector:sel_registerName("hasPearlSupport")]
		    && ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("hasPearlSupport"));
		BOOL has_id = [res respondsToSelector:sel_registerName("hasEnrolledIdentities")]
		    && ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("hasEnrolledIdentities"));
		BOOL cap = [res respondsToSelector:sel_registerName("hasBiometricAuthenticationCapabilityEnabled")]
		    && ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("hasBiometricAuthenticationCapabilityEnabled"));
		BOOL det = [res respondsToSelector:sel_registerName("isPearlDetectEnabled")]
		    && ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("isPearlDetectEnabled"));
		unsigned long long lo = [res respondsToSelector:sel_registerName("biometricLockoutState")]
		    ? ((unsigned long long (*)(id, SEL))objc_msgSend)(res, sel_registerName("biometricLockoutState")) : 99;
		say("sync (%s): enabled=%d pearl=%d enrolled=%d cap=%d detect=%d lockout=%llu", why, en, pearl, has_id, cap, det, lo);
	} else {
		say("sync (%s): enabled=%d (SBUIBiometricResource not ready yet)", why, en);
	}
}

static IMP o_bki_init, o_bki_enrolled, o_pl_vdl;

static id __attribute__((ns_returns_retained))
my_bki_init(__attribute__((ns_consumed)) id self, SEL _cmd)
{
	void *raw = ((void *(*)(void *, SEL))o_bki_init)((__bridge_retained void *)self, _cmd);
	id r = (__bridge_transfer id)raw;
	if (r) {
		sb_bki = r;
		BOOL pearl = [r respondsToSelector:sel_registerName("isPearlIDCapable")]
		    && ((BOOL (*)(id, SEL))objc_msgSend)(r, sel_registerName("isPearlIDCapable"));
		BOOL en = sb_face_enabled();
		say("_SBUIBiometricKitInterface init: pearlCapable=%d sbFaceEnabled=%d", pearl, en);
	}
	return r;
}

static BOOL
my_bki_enrolled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return sb_face_enabled();
}

static void
my_pl_vdl(id self, SEL _cmd)
{
	((void (*)(id, SEL))o_pl_vdl)(self, _cmd);
	static BOOL said;
	if (!said) {
		said = YES;
		say("CSProudLockViewController loaded (native Lock Screen padlock active)");
	}
}

static BOOL sb_hooked, pl_hooked;

static void hook_biometrickit(void);

static void
hook_springboard(void)
{
	hook_biometrickit();
	Class bki = objc_getClass("_SBUIBiometricKitInterface");
	if (!sb_hooked && bki != Nil) {
		sb_hooked = YES;
		int before = hooks_done;
		replace(bki, "init", (IMP)my_bki_init, &o_bki_init);
		replace(bki, "hasEnrolledIdentities", (IMP)my_bki_enrolled, &o_bki_enrolled);
		say("_SBUIBiometricKitInterface: %d of 2 hooked", hooks_done - before);
	}
	Class pl = objc_getClass("CSProudLockViewController");
	if (!pl_hooked && pl != Nil) {
		pl_hooked = YES;
		replace(pl, "viewDidLoad", (IMP)my_pl_vdl, &o_pl_vdl);
	}
}

/* ============================================= Settings ================================================================== */

static void
set_unlock_enabled(BOOL on, const char *why)
{
	[ui_prefs() setBool:on forKey:@"purchasesEnabled"];
	[ui_prefs() setBool:on forKey:@"autofillEnabled"];
	[ui_prefs() setBool:on forKey:@"unlockEnabled"];
	[ui_prefs() synchronize];
	notify_post(UI_CHANGED);
	say("pane: iPhone Unlock %s (%s)", on ? "ON" : "OFF", why);
}

static NSString *
describe(id o)
{
	if (!o) {
		return @"nil";
	}
	NSString *d = [NSString stringWithFormat:@"%@: %@", NSStringFromClass([o class]), o];
	return d.length > 120 ? [[d substringToIndex:120] stringByAppendingString:@"..."] : d;
}

static id
the_identity(void)
{
	Class C = objc_getClass("BKIdentity");
	SEL make = sel_registerName("identity");
	id i = [C respondsToSelector:make] ? ((id (*)(id, SEL))objc_msgSend)(C, make) : [[C alloc] init];

	@try {
		[i setValue:[[NSUUID alloc] initWithUUIDString:IDENTITY_UUID] forKey:@"uuid"];
		[i setValue:@501 forKey:@"userID"];
		[i setValue:@2 forKey:@"type"];    /* BKIdentityTypePearl */
		[i setValue:@"Face" forKey:@"name"];
		NSDate *when = [ui_prefs() objectForKey:@"enrolledAt"];
		[i setValue:[when isKindOfClass:NSDate.class] ? when : [NSDate date] forKey:@"creationTime"];
		[i setValue:standin forKey:@"device"];
	} @catch (NSException *e) {
		say("pearl: identity not filled: %s", e.reason.UTF8String ?: "?");
	}
	return i;
}

static id
configuration(void)
{
	Class C = objc_getClass("BKUserProtectedConfiguration");
	id c = [C instancesRespondToSelector:@selector(initWithDictionary:effective:)]
	    ? [(id<DarwinFaceRuntime>)[C alloc] initWithDictionary:@{} effective:NO]
	    : [[C alloc] init];
	NSUserDefaults *d = ui_prefs();

	@try {
		[c setValue:@([d boolForKey:@"unlockEnabled"]) forKey:@"unlockEnabled"];
		[c setValue:@([d boolForKey:@"attentionDetectionEnabled"]) forKey:@"attentionDetectionEnabled"];
		[c setValue:@NO forKey:@"identificationEnabled"];
		[c setValue:@NO forKey:@"loginEnabled"];
		[c setValue:@NO forKey:@"applePayEnabled"];
		[c setValue:@NO forKey:@"periocularFaceIDMatchEnabled"];
	} @catch (NSException *e) {
		say("pearl: configuration not filled: %s", e.reason.UTF8String ?: "?");
	}
	return c;
}

static void
keep_configuration(id c)
{
	NSUserDefaults *d = ui_prefs();

	@try {
		NSNumber *u = [c valueForKey:@"unlockEnabled"], *a = [c valueForKey:@"attentionDetectionEnabled"];
		if ([u isKindOfClass:NSNumber.class]) {
			[d setBool:u.boolValue forKey:@"unlockEnabled"];
		}
		if ([a isKindOfClass:NSNumber.class]) {
			[d setBool:a.boolValue forKey:@"attentionDetectionEnabled"];
		}
		say("pearl: configuration kept: unlock %d, attention %d", [d boolForKey:@"unlockEnabled"],
		    [d boolForKey:@"attentionDetectionEnabled"]);
	} @catch (NSException *e) {
		say("pearl: configuration not read: %s", e.reason.UTF8String ?: "?");
	}
	[d synchronize];
	notify_post(UI_CHANGED);
}

struct darwin_block_desc {
	unsigned long reserved, size;
	void *rest[];
};
struct darwin_block {
	void *isa;
	int flags, reserved;
	void *invoke;
	struct darwin_block_desc *desc;
};

static const char *
block_signature(id block)
{
	struct darwin_block *b = (__bridge struct darwin_block *)block;

	if (!b || !(b->flags & (1 << 30))) {
		return NULL;
	}
	int i = (b->flags & (1 << 25)) ? 2 : 0;
	return (const char *)b->desc->rest[i];
}

static NSString *
block_args(id block)
{
	const char *sig = block_signature(block);
	NSMethodSignature *ms = nil;

	@try {
		ms = sig ? [NSMethodSignature signatureWithObjCTypes:sig] : nil;
	} @catch (NSException *e) {
		ms = nil;
	}
	if (!ms) {
		return nil;
	}
	NSMutableString *args = [NSMutableString string];
	for (NSUInteger i = 1; i < ms.numberOfArguments; i++) {
		const char *t = [ms getArgumentTypeAtIndex:i];
		[args appendFormat:@"%c", t[0] == '@' ? '@' : (t[0] == 'B' || t[0] == 'c') ? 'B' : '?'];
	}
	return args;
}

static void
reply_ok(id block, const char *what)
{
	if (!block) {
		return;
	}
	NSString *args = block_args(block);
	if (!args) {
		say("pearl: %s: reply block without a signature: NOT called", what);
		return;
	}
	id copy = [block copy];
	void *fn = ((__bridge struct darwin_block *)copy)->invoke;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		if (args.length == 0) {
			((void (*)(id))fn)(copy);
		} else if ([args isEqualToString:@"@"]) {
			((void (*)(id, id))fn)(copy, nil);
		} else if ([args isEqualToString:@"B"]) {
			((void (*)(id, BOOL))fn)(copy, YES);
		} else if ([args isEqualToString:@"B@"]) {
			((void (*)(id, BOOL, id))fn)(copy, YES, nil);
		} else if ([args isEqualToString:@"@B"]) {
			((void (*)(id, id, BOOL))fn)(copy, nil, YES);
		} else if ([args isEqualToString:@"@@"]) {
			((void (*)(id, id, id))fn)(copy, nil, nil);
		} else {
			say("pearl: %s: reply arguments \"%s\" not known: NOT called", what, args.UTF8String);
		}
	});
}

/* ---- BKDevicePearl stand-in ---- */

static Class
pearl_class(void)
{
	Class c = objc_getClass("BKDevicePearl");
	return c ? c : objc_getClass("BKDevice");
}

@interface DarwinFacePearlStandIn : NSProxy
@property (nonatomic, strong) id darwinDescriptor;
@property (nonatomic, weak) id darwinDelegate;
@property (nonatomic, strong) id darwinQueue;
@end

static void reset_face(const char *why);

@implementation DarwinFacePearlStandIn

- (id)identitiesWithError:(NSError **)e
{
	if (e) *e = nil;
	BOOL en = in_sb ? sb_face_enabled() : engine_enrolled();
	return en ? @[ the_identity() ] : @[];
}
- (id)identitiesForUser:(unsigned int)u error:(NSError **)e { (void)u; return [self identitiesWithError:e]; }
- (id)identityForUUID:(NSUUID *)uuid error:(NSError **)e
{
	if (e) *e = nil;
	BOOL en = in_sb ? sb_face_enabled() : engine_enrolled();
	return en && [uuid.UUIDString isEqualToString:IDENTITY_UUID] ? the_identity() : nil;
}
- (id)maxIdentityCountWithError:(NSError **)e { if (e) *e = nil; return @1; }
- (id)freeIdentityCountForUser:(unsigned int)u error:(NSError **)e
{
	(void)u;
	if (e) *e = nil;
	BOOL en = in_sb ? sb_face_enabled() : engine_enrolled();
	return @(en ? 0 : 1);
}
- (BOOL)bioLockoutState:(long long *)st forUser:(unsigned int)u error:(NSError **)e
{
	(void)u;
	if (e) *e = nil;
	/* BKLockoutState: 1 = Unlocked, 2 = PasscodeRequiredAfterReboot -> SBUIBiometricLockoutState 0 / 4. */
	long long state = 1;
	if (in_sb && find_passcode() && ep_is_locked() && ep_face_allowed && !ep_face_allowed()) {
		state = 2;
	}
	if (st) *st = state;
	return YES;
}
- (BOOL)extendedBioLockoutState:(long long *)st forUser:(unsigned int)u error:(NSError **)e
{
	return [self bioLockoutState:st forUser:u error:e];
}
- (BOOL)forceBioLockoutForUser:(unsigned int)u error:(NSError **)e { (void)u; if (e) *e = nil; return YES; }
- (BOOL)dropAllUnlockTokensWithError:(NSError **)e { if (e) *e = nil; return YES; }
- (BOOL)setAutoRetryEnabled:(BOOL)enabled forUser:(unsigned int)u error:(NSError **)e { (void)enabled; (void)u; if (e) *e = nil; return YES; }
- (BOOL)biometryAvailability:(long long *)st forUser:(unsigned int)u error:(NSError **)e { (void)u; if (st) *st = 0; if (e) *e = nil; return YES; }
- (BOOL)expressModeState:(long long *)st forUser:(unsigned int)u error:(NSError **)e { (void)u; if (st) *st = 0; if (e) *e = nil; return YES; }
- (BOOL)deviceHardwareState:(unsigned long long *)st error:(NSError **)e { if (st) *st = 0; if (e) *e = nil; return YES; }
- (id)supportsPeriocularEnrollmentWithError:(NSError **)e { if (e) *e = nil; return @NO; }
- (id)createMatchOperationWithError:(NSError **)e
{
	if (e) *e = nil;
	Class C = objc_getClass("DarwinFaceMatchOperation");
	id op = C ? [(id<DarwinFaceRuntime>)[C alloc] initWithDevice:(id)self] : nil;
	return op;
}
- (id)createPresenceDetectOperationWithError:(NSError **)e
{
	if (e) *e = nil;
	Class C = objc_getClass("DarwinFacePresenceOperation");
	id op = C ? [(id<DarwinFaceRuntime>)[C alloc] initWithDevice:(id)self] : nil;
	return op;
}
- (id)protectedConfigurationForUser:(unsigned int)u error:(NSError **)e { (void)u; if (e) *e = nil; return configuration(); }
- (id)effectiveProtectedConfigurationForUser:(unsigned int)u error:(NSError **)e { (void)u; if (e) *e = nil; return configuration(); }
- (BOOL)setProtectedConfiguration:(id)c forUser:(unsigned int)u credentialSet:(id)cs error:(NSError **)e
{
	(void)u; (void)cs;
	keep_configuration(c);
	if (e) *e = nil;
	return YES;
}
- (BOOL)removeIdentity:(id)i error:(NSError **)e
{
	(void)i;
	reset_face("the face was removed");
	if (e) *e = nil;
	return YES;
}
- (BOOL)removeAllIdentitiesForUser:(unsigned int)u error:(NSError **)e { (void)u; return [self removeIdentity:nil error:e]; }
- (void)setProtectedConfiguration:(id)c forUser:(unsigned int)u credentialSet:(id)cs reply:(id)r
{
	(void)u; (void)cs;
	keep_configuration(c);
	reply_ok(r, "setProtectedConfiguration:forUser:credentialSet:reply:");
}
- (void)setProtectedConfiguration:(id)c forUser:(unsigned int)u credentialSet:(id)cs async:(BOOL)a reply:(id)r
{
	(void)u; (void)cs; (void)a;
	keep_configuration(c);
	reply_ok(r, "setProtectedConfiguration:forUser:credentialSet:async:reply:");
}
- (void)removeIdentity:(id)i reply:(id)r { [self removeIdentity:i error:NULL]; reply_ok(r, "removeIdentity:reply:"); }
- (void)removeIdentity:(id)i async:(BOOL)a reply:(id)r { (void)a; [self removeIdentity:i error:NULL]; reply_ok(r, "removeIdentity:async:reply:"); }
- (void)removeAllIdentitiesForUser:(unsigned int)u reply:(id)r { (void)u; [self removeIdentity:nil error:NULL]; reply_ok(r, "removeAllIdentitiesForUser:reply:"); }
- (void)removeAllIdentitiesForUser:(unsigned int)u async:(BOOL)a reply:(id)r
{
	(void)u; (void)a;
	[self removeIdentity:nil error:NULL];
	reply_ok(r, "removeAllIdentitiesForUser:async:reply:");
}
- (BOOL)updateIdentity:(id)i error:(NSError **)e { (void)i; if (e) *e = nil; return YES; }
- (void)updateIdentity:(id)i reply:(id)r { (void)i; reply_ok(r, "updateIdentity:reply:"); }
- (void)updateIdentity:(id)i async:(BOOL)a reply:(id)r { (void)i; (void)a; reply_ok(r, "updateIdentity:async:reply:"); }
- (id)createEnrollOperationWithError:(NSError **)e
{
	if (e) *e = nil;
	Class C = objc_getClass("DarwinFaceEnrollOperation");
	id op = C ? [(id<DarwinFaceRuntime>)[C alloc] initWithDevice:(id)self] : nil;
	say("pearl: createEnrollOperationWithError: -> %s", describe(op).UTF8String);
	return op;
}
- (id)descriptor { return self.darwinDescriptor; }
- (void)setDescriptor:(id)d { self.darwinDescriptor = d; }
- (id)delegate { return self.darwinDelegate; }
- (void)setDelegate:(id)d { self.darwinDelegate = d; }
- (id)queue { return self.darwinQueue; }
- (void)setQueue:(id)q { self.darwinQueue = q; }
- (id)dispatchQueue { return self.darwinQueue; }
- (long long)pearlState { return 0; }

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *s = [pearl_class() instanceMethodSignatureForSelector:sel];
	if (!s) {
		s = [NSObject instanceMethodSignatureForSelector:sel];
	}
	if (!s) {
		say("pearl: UNKNOWN selector %s (answered nil)", sel_getName(sel));
		s = [NSMethodSignature signatureWithObjCTypes:"@@:"];
	}
	return s;
}

- (void)forwardInvocation:(NSInvocation *)inv
{
	static NSMutableDictionary *seen;
	if (!seen) {
		seen = [NSMutableDictionary dictionary];
	}
	NSString *name = NSStringFromSelector(inv.selector);
	NSUInteger n = [seen[name] unsignedIntegerValue] + 1;
	seen[name] = @(n);
	NSMethodSignature *sig = inv.methodSignature;
	if (n <= 2) {
		say("pearl: NOT ANSWERED -%s returns %s", name.UTF8String, sig.methodReturnType);
	}
	NSUInteger len = sig.methodReturnLength;
	if (len) {
		void *zero = calloc(1, len);
		[inv setReturnValue:zero];
		free(zero);
	}
}

- (BOOL)respondsToSelector:(SEL)sel { return [pearl_class() instancesRespondToSelector:sel]; }
- (BOOL)isKindOfClass:(Class)c { return [pearl_class() isSubclassOfClass:c]; }
- (BOOL)isMemberOfClass:(Class)c { return c == pearl_class(); }
- (BOOL)conformsToProtocol:(Protocol *)p { return [pearl_class() conformsToProtocol:p]; }
- (NSString *)description { return @"<BKDevicePearl stand-in (HackiOS Face ID)>"; }

@end

static void
reset_face(const char *why)
{
	say("pearl: %s -> engine %s", why, engine_ask(@"RESET").UTF8String ?: "absent");
	enrolled_forget();
	[ui_prefs() removeObjectForKey:@"enrolledAt"];
	set_unlock_enabled(NO, why);
}

static BOOL
is_pearl_descriptor(id d)
{
	@try {
		return d != nil && [[d valueForKey:@"type"] integerValue] == 2;
	} @catch (NSException *e) {
		return NO;
	}
}

static void
once(const char *what)
{
	static NSMutableSet *said;
	if (!said) {
		said = [NSMutableSet set];
	}
	NSString *k = @(what);
	if (![said containsObject:k]) {
		[said addObject:k];
		say("pearl: %s", what);
	}
}

static NSArray *
with_pearl(NSArray *devices)
{
	if (devices != nil && ![devices isKindOfClass:NSArray.class]) {
		return devices;
	}
	for (id d in devices) {
		if (is_pearl_descriptor(d)) {
			return devices;
		}
	}
	Class D = objc_getClass("BKDeviceDescriptor");
	SEL s = sel_registerName("deviceDescriptorForType:");
	id p = [D respondsToSelector:s] ? ((id (*)(id, SEL, long long))objc_msgSend)(D, s, 2) : nil;
	return p ? [(devices ?: @[]) arrayByAddingObject:p] : devices;
}

static IMP o_avail_failure, o_avail, o_dev_desc;

static BOOL
my_pearl_available(id self, SEL _cmd, BOOL *failure)
{
	(void)self; (void)_cmd;
	once("+[BKDevicePearl deviceAvailableWithFailure:] -> YES");
	if (failure) {
		*failure = NO;
	}
	return YES;
}

static id
my_devices_failure(id self, SEL _cmd, BOOL *failure)
{
	once("+[BKDeviceManager availableDevicesWithFailure:] -> with Face ID device");
	id r = with_pearl(((id (*)(id, SEL, BOOL *))o_avail_failure)(self, _cmd, failure));
	if (failure) {
		*failure = NO;
	}
	return r;
}

static id
my_devices(id self, SEL _cmd)
{
	once("+[BKDeviceManager availableDevices] -> with Face ID device");
	return with_pearl(((id (*)(id, SEL))o_avail)(self, _cmd));
}

static id
my_device_with(id self, SEL _cmd, id d, NSError *__autoreleasing *e)
{
	id r = ((id (*)(id, SEL, id, NSError *__autoreleasing *))o_dev_desc)(self, _cmd, d, e);
	if (!r && is_pearl_descriptor(d)) {
		if (e) {
			*e = nil;
		}
		[standin setDarwinDescriptor:d];
		once("+[BKDevice deviceWithDescriptor:error:] -> stand-in Face ID device");
		return standin;
	}
	return r;
}

static BOOL my_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }

static BOOL
my_pearl_avail_ui(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	once("+[BKUIPearlEnrollController isPearlAvailable] -> YES");
	return YES;
}

/* Prefer the classic circular enrolment screen over the Dynamic Island variant. */
static id __attribute__((ns_returns_retained))
my_jindo_alloc(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	once("using classic enrolment screen instead of island variant");
	return [objc_getClass("BKUIPearlEnrollViewController") alloc];
}

static id __attribute__((ns_returns_retained))
my_jindo_alloc_zone(id self, SEL _cmd, struct _NSZone *z)
{
	(void)self; (void)_cmd;
	return [objc_getClass("BKUIPearlEnrollViewController") allocWithZone:z];
}

static IMP o_auth1, o_auth2;

static id
plain_auth_context(NSError *__autoreleasing *e, const char *where)
{
	id ctx = [[NSClassFromString(@"LAContext") alloc] init];
	SEL s = sel_registerName("externalizedContext");
	NSData *data = [ctx respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(ctx, s) : nil;
	if (![data isKindOfClass:NSData.class]) {
		data = [NSData data];
	}
	say("pearl: %s: no SEP context (%s) -> plain LAContext data (%lu bytes)", where,
	    e && *e ? [(*e).localizedDescription UTF8String] : "no error", (unsigned long)data.length);
	if (e) {
		*e = nil;
	}
	return data;
}

static id
my_auth1(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	id r = ((id (*)(id, SEL, NSError *__autoreleasing *))o_auth1)(self, _cmd, e);
	return r ?: plain_auth_context(e, "getAuthContextForCredentialError:");
}

static id
my_auth2(id self, SEL _cmd, NSError *__autoreleasing *e, id __autoreleasing *ac)
{
	id r = ((id (*)(id, SEL, NSError *__autoreleasing *, id __autoreleasing *))o_auth2)(self, _cmd, e, ac);
	if (!r) {
		r = plain_auth_context(e, "getAuthContextForCredentialError:authContext:");
		if (ac) {
			*ac = r;
		}
	}
	return r;
}

/* Skip enrolment chime buffers (can abort AVFAudio on channel count mismatch) while keeping haptics. */
static void
my_audio1(id self, SEL _cmd, id buffer, id completion)
{
	(void)self; (void)_cmd; (void)buffer;
	once("enrolment sound skipped");
	reply_ok(completion, "BKUIPearlAudioSession scheduleBuffer:completionHandler:");
}

static void
my_audio2(id self, SEL _cmd, id buffer, id when, unsigned long long options, id completion)
{
	(void)self; (void)_cmd; (void)buffer; (void)when; (void)options;
	reply_ok(completion, "BKUIPearlAudioSession scheduleBuffer:atTime:options:completionHandler:");
}

static void my_nothing(id self, SEL _cmd) { (void)self; (void)_cmd; }

/* ---- Light enrolment screen + smiley placeholder before camera preview ---- */

static BOOL
near_white(CGColorRef c)
{
	if (!c) {
		return NO;
	}
	UIColor *u = [UIColor colorWithCGColor:c];
	CGFloat r = 0, g = 0, b = 0, a = 0, w = 0;
	if ([u getRed:&r green:&g blue:&b alpha:&a]) {
		return a > 0.05 && r > 0.8 && g > 0.8 && b > 0.8;
	}
	if ([u getWhite:&w alpha:&a]) {
		return a > 0.05 && w > 0.8;
	}
	return NO;
}

static void
recolor_layer(CALayer *l)
{
	CGColorRef black = [UIColor blackColor].CGColor;
	if (near_white(l.backgroundColor)) {
		l.backgroundColor = black;
	}
	if ([l isKindOfClass:CAShapeLayer.class]) {
		CAShapeLayer *sh = (CAShapeLayer *)l;
		if (near_white(sh.fillColor)) {
			sh.fillColor = black;
		}
		if (near_white(sh.strokeColor)) {
			sh.strokeColor = black;
		}
	}
	for (CALayer *sub in l.sublayers) {
		recolor_layer(sub);
	}
}

static void
recolor_view(UIView *v)
{
	if (near_white(v.backgroundColor.CGColor)) {
		v.backgroundColor = [UIColor blackColor];
	}
	recolor_layer(v.layer);
}

static int screen_state;
static NSHashTable *rings;
static const NSInteger kGlyphTag = 0xFACE1D;

static UIBezierPath *
circle_path(CGFloat r)
{
	return [UIBezierPath bezierPathWithOvalInRect:CGRectMake(-r, -r, 2 * r, 2 * r)];
}

static UIBezierPath *
features_path(CGFloat r, CGFloat nose_dy, CGFloat smile_dy)
{
	UIBezierPath *p = [UIBezierPath bezierPath];
	{
		const CGFloat x = 0.04 * r, bottom = 0.15 * r + nose_dy, rho = 0.12 * r;
		[p moveToPoint:CGPointMake(x, -0.30 * r + nose_dy)];
		[p addLineToPoint:CGPointMake(x, bottom - rho)];
		[p addArcWithCenter:CGPointMake(x - rho, bottom - rho) radius:rho startAngle:0 endAngle:M_PI_2 clockwise:YES];
		[p addLineToPoint:CGPointMake(-0.12 * r, bottom)];
	}
	[p moveToPoint:CGPointMake(-0.28 * r, 0.39 * r + smile_dy)];
	[p addQuadCurveToPoint:CGPointMake(0.28 * r, 0.39 * r + smile_dy) controlPoint:CGPointMake(0.0, 0.57 * r + smile_dy)];
	return p;
}

static UIBezierPath *
eyes_path(CGFloat r)
{
	UIBezierPath *p = [UIBezierPath bezierPath];
	[p moveToPoint:CGPointMake(-0.38 * r, -0.30 * r)];
	[p addLineToPoint:CGPointMake(-0.38 * r, -0.14 * r)];
	[p moveToPoint:CGPointMake(0.38 * r, -0.30 * r)];
	[p addLineToPoint:CGPointMake(0.38 * r, -0.14 * r)];
	return p;
}

static CAShapeLayer *
face_layer(void)
{
	CAShapeLayer *sh = [CAShapeLayer layer];
	sh.fillColor = UIColor.clearColor.CGColor;
	sh.lineCap = kCALineCapRound;
	sh.lineJoin = kCALineJoinRound;
	return sh;
}

static void
place_glyph(UIView *ring)
{
	UIView *g = [ring viewWithTag:kGlyphTag];
	if (!g) {
		g = [[UIView alloc] init];
		g.tag = kGlyphTag;
		g.userInteractionEnabled = NO;
		g.backgroundColor = UIColor.clearColor;
		[g.layer addSublayer:face_layer()];
		[g.layer addSublayer:face_layer()];
		[g.layer addSublayer:face_layer()];
		[ring addSubview:g];
	}
	CGPoint c = CGPointMake(CGRectGetMidX(ring.bounds), CGRectGetMidY(ring.bounds));
	CGFloat radius = MIN(ring.bounds.size.width, ring.bounds.size.height) / 2;
	@try {
		CGPoint ec = [[(NSObject *)ring valueForKey:@"enrollViewCenter"] CGPointValue];
		if (ec.x > 0 && ec.y > 0) {
			c = ec;
		}
		CGFloat r = [[(NSObject *)ring valueForKey:@"radius"] doubleValue];
		if (r > 10) {
			radius = r;
		}
	} @catch (NSException *e) {
	}
	CGFloat fr = radius * 0.26;
	CGFloat pad = 6;
	g.frame = CGRectMake(c.x - fr - pad, c.y - fr - pad, 2 * fr + 2 * pad, 2 * fr + 2 * pad);
	CGFloat px = 1.0 / (ring.window.screen.scale > 0 ? ring.window.screen.scale : [UIScreen mainScreen].scale);
	CGFloat width = MAX(1.0, radius * 0.0242);
	CGColorRef grey = [UIColor colorWithWhite:0 alpha:0.34].CGColor;
	CGAffineTransform move = CGAffineTransformMakeTranslation(fr + pad, fr + pad);
	NSArray *layers = g.layer.sublayers;
	if (layers.count < 3) {
		return;
	}
	CAShapeLayer *circle = layers[0], *features = layers[1], *eyes = layers[2];
	UIBezierPath *cp = circle_path(fr), *fp = features_path(fr, 1 * px, 6 * px), *ep = eyes_path(fr);
	[cp applyTransform:move];
	[fp applyTransform:move];
	[ep applyTransform:move];
	circle.frame = features.frame = eyes.frame = g.bounds;
	circle.path = cp.CGPath;
	features.path = fp.CGPath;
	eyes.path = ep.CGPath;
	circle.lineWidth = width * 1.05;
	features.lineWidth = width;
	eyes.lineWidth = width * 1.21;
	circle.strokeColor = features.strokeColor = eyes.strokeColor = grey;
	g.hidden = screen_state > 2;
	[ring bringSubviewToFront:g];
}

static void
glyphs_update(void)
{
	for (UIView *r in rings.allObjects) {
		place_glyph(r);
	}
}

static IMP o_ring_layout, o_pill_layout, o_pill_state, o_enroll_bg, o_instr_dark, o_vc_state, o_vc_left, o_vc_setdark,
    o_vc_forcedark, o_vc_layout;

static void
my_ring_layout(id self, SEL _cmd)
{
	((void (*)(id, SEL))o_ring_layout)(self, _cmd);
	recolor_view((UIView *)self);
	if (!rings) {
		rings = [NSHashTable weakObjectsHashTable];
	}
	[rings addObject:self];
	place_glyph((UIView *)self);
}

static void
my_pill_layout(id self, SEL _cmd)
{
	((void (*)(id, SEL))o_pill_layout)(self, _cmd);
	recolor_view((UIView *)self);
}

static void
my_pill_state(id self, SEL _cmd, long long st, BOOL a)
{
	((void (*)(id, SEL, long long, BOOL))o_pill_state)(self, _cmd, st, a);
	recolor_view((UIView *)self);
}

static void
my_enroll_bg(id self, SEL _cmd, UIColor *c)
{
	(void)c;
	((void (*)(id, SEL, id))o_enroll_bg)(self, _cmd, [UIColor whiteColor]);
}

static void
my_instr_dark(id self, SEL _cmd, BOOL d)
{
	(void)d;
	((void (*)(id, SEL, BOOL))o_instr_dark)(self, _cmd, NO);
}

static void
my_vc_state(id self, SEL _cmd, long long st, BOOL a, id completion)
{
	((void (*)(id, SEL, long long, BOOL, id))o_vc_state)(self, _cmd, st, a, completion);
	screen_state = (int)st;
	glyphs_update();
	SEL left = sel_registerName("_updateLeftBarButtonItem");
	if ([self respondsToSelector:left]) {
		((void (*)(id, SEL))objc_msgSend)(self, left);
	}
}

static void
my_vc_left(id self, SEL _cmd)
{
	((void (*)(id, SEL))o_vc_left)(self, _cmd);
	UIViewController *vc = (UIViewController *)self;
	NSMutableArray *items = [NSMutableArray arrayWithObject:vc.navigationItem];
	for (UIViewController *p = vc.parentViewController; p; p = p.parentViewController) {
		[items addObject:p.navigationItem];
	}
	for (UINavigationItem *ni in items) {
		if (!ni.leftBarButtonItem || screen_state < 3) {
			if (screen_state < 3 && ni.rightBarButtonItem.tag == kGlyphTag) {
				ni.rightBarButtonItem = nil;
			}
			continue;
		}
		if (ni.rightBarButtonItem.tag != kGlyphTag) {
			UIBarButtonItem *done = [[UIBarButtonItem alloc] initWithTitle:@"Done" style:UIBarButtonItemStyleDone target:self
			    action:sel_registerName("escapeHatchButtonPressed")];
			done.tag = kGlyphTag;
			ni.rightBarButtonItem = done;
			say("pane: Done added next to Cancel");
		}
	}
}

static void
my_vc_setdark(id self, SEL _cmd, BOOL d)
{
	(void)d;
	((void (*)(id, SEL, BOOL))o_vc_setdark)(self, _cmd, NO);
}

static void
light(UIViewController *vc)
{
	vc.overrideUserInterfaceStyle = UIUserInterfaceStyleLight;
	if (vc.viewIfLoaded) {
		vc.view.backgroundColor = [UIColor whiteColor];
	}
}

static void
my_vc_forcedark(id self, SEL _cmd, BOOL d, BOOL a)
{
	(void)d;
	((void (*)(id, SEL, BOOL, BOOL))o_vc_forcedark)(self, _cmd, NO, a);
	light((UIViewController *)self);
}

static void
my_vc_layout(id self, SEL _cmd)
{
	((void (*)(id, SEL))o_vc_layout)(self, _cmd);
	light((UIViewController *)self);
}

/* ---- Settings Face ID & Passcode pane (PreferencesUI on iOS 18, PasscodeAndBiometricsSettings on iOS 26/27) ---- */

static NSArray *
templates(void)
{
	return engine_enrolled() ? @[ [[NSUUID alloc] initWithUUIDString:IDENTITY_UUID] ] : @[];
}

static void
reload_pane(id controller)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		if ([controller respondsToSelector:@selector(reloadSpecifiers)]) {
			[controller performSelector:@selector(reloadSpecifiers)];
		}
	});
}

static IMP o_stored, o_fetch, o_unlock_get, o_purch_get, o_purch_set, o_fill_get, o_fill_set, o_unlock_set, o_unlock_set_pearl,
    o_enroll_avail, o_enrolled, o_delete_all, o_delete_check;

static id
my_stored(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return templates();
}

static void
my_fetch(id self, SEL _cmd, id block)
{
	(void)self; (void)_cmd;
	if (!block) {
		return;
	}
	NSString *args = block_args(block);
	NSArray *list = templates();
	say("pane: fetchBiometricTemplateUUIDsWithCompletion: -> %lu template(s) (block \"%s\")", (unsigned long)list.count,
	    args.UTF8String ?: "?");
	id copy = [block copy];
	void *fn = ((__bridge struct darwin_block *)copy)->invoke;
	dispatch_async(dispatch_get_main_queue(), ^{
		if ([args isEqualToString:@"@"]) {
			((void (*)(id, id))fn)(copy, list);
		} else if ([args isEqualToString:@"@@"]) {
			((void (*)(id, id, id))fn)(copy, list, nil);
		} else if ([args isEqualToString:@"B@"]) {
			((void (*)(id, BOOL, id))fn)(copy, YES, list);
		} else if (args && args.length == 0) {
			((void (*)(id))fn)(copy);
		} else {
			say("pane: fetch block arguments \"%s\" not known: NOT called", args.UTF8String ?: "?");
		}
	});
}

static id
my_unlock_get(id self, SEL _cmd, id specifier)
{
	(void)self; (void)_cmd; (void)specifier;
	return @([ui_prefs() boolForKey:@"unlockEnabled"]);
}

static id
my_purch_get(id self, SEL _cmd, id specifier)
{
	(void)self; (void)_cmd; (void)specifier;
	return @([ui_prefs() boolForKey:@"purchasesEnabled"]);
}

static void
my_purch_set(id self, SEL _cmd, id value, id specifier)
{
	(void)_cmd; (void)specifier;
	[ui_prefs() setBool:[value boolValue] forKey:@"purchasesEnabled"];
	say("pane: iTunes & App Store switched %s (switch only)", [value boolValue] ? "ON" : "OFF");
	reload_pane(self);
}

static id
my_fill_get(id self, SEL _cmd, id specifier)
{
	(void)self; (void)_cmd; (void)specifier;
	return @([ui_prefs() boolForKey:@"autofillEnabled"]);
}

static void
my_fill_set(id self, SEL _cmd, id value, id specifier)
{
	(void)_cmd; (void)specifier;
	[ui_prefs() setBool:[value boolValue] forKey:@"autofillEnabled"];
	say("pane: Password AutoFill switched %s (switch only)", [value boolValue] ? "ON" : "OFF");
	reload_pane(self);
}

static void
my_unlock_set(id self, SEL _cmd, id value, id specifier)
{
	(void)_cmd; (void)specifier;
	BOOL on = [value boolValue];
	say("pane: iPhone Unlock switched %s", on ? "ON" : "OFF");
	[ui_prefs() setBool:on forKey:@"unlockEnabled"];
	[ui_prefs() synchronize];
	notify_post(UI_CHANGED);
	reload_pane(self);
}

static BOOL
my_enroll_avail(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	once("isEnrollmentAvailable -> YES");
	return YES;
}

static BOOL
my_enrolled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return engine_enrolled();
}

static void
my_delete_all(id self, SEL _cmd)
{
	(void)_cmd;
	reset_face("Reset Face ID");
	reload_pane(self);
}

static void
my_delete_check(id self, SEL _cmd, id specifier)
{
	say("pane: Reset Face ID pressed (%lu template(s))", (unsigned long)templates().count);
	((void (*)(id, SEL, id))o_delete_check)(self, _cmd, specifier);
}

/* ---- runtime subclass of BKEnrollPearlOperation ---- */

static const void *k_socket = &k_socket, *k_pass = &k_pass;

static int
op_socket(id op)
{
	NSNumber *n = objc_getAssociatedObject(op, k_socket);
	return n ? n.intValue : -1;
}

static void
op_set_socket(id op, int s)
{
	objc_setAssociatedObject(op, k_socket, @(s), OBJC_ASSOCIATION_RETAIN);
}

static id
op_get(id op, const char *name)
{
	SEL s = sel_registerName(name);
	return [op respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(op, s) : nil;
}

static void
op_tell(id me, SEL sel, id arg)
{
	id d = op_get(me, "delegate");
	dispatch_queue_t q = (dispatch_queue_t)op_get(me, "queue") ?: dispatch_get_main_queue();

	if (!d) {
		return;
	}
	if (![d respondsToSelector:sel]) {
		say("pearl: enrol delegate %s does not take %s", describe(d).UTF8String, sel_getName(sel));
		return;
	}
	dispatch_async(q, ^{
		((void (*)(id, SEL, id, id))objc_msgSend)(d, sel, me, arg);
	});
}

static void
op_tell_number(id me, SEL sel, long long why)
{
	id d = op_get(me, "delegate");
	dispatch_queue_t q = (dispatch_queue_t)op_get(me, "queue") ?: dispatch_get_main_queue();

	if (![d respondsToSelector:sel]) {
		return;
	}
	dispatch_async(q, ^{
		((void (*)(id, SEL, id, long long))objc_msgSend)(d, sel, me, why);
	});
}

static void
op_finish(id me)
{
	id i = the_identity();
	id d = op_get(me, "delegate");

	say("pearl: enrolment finished: %s", describe(i).UTF8String);
	SEL with_result = sel_registerName("enrollOperation:finishedWithEnrollResult:");
	Class R = objc_getClass("BKEnrollPearlResultInfo") ?: objc_getClass("BKEnrollResultInfo");
	if ([d respondsToSelector:with_result] && R) {
		id result = [[R alloc] init];
		@try {
			[result setValue:i forKey:@"enrolledIdentity"];
		} @catch (NSException *e) {
			say("pearl: enrol result not filled: %s", e.reason.UTF8String ?: "?");
		}
		op_tell(me, with_result, result);
	} else {
		op_tell(me, sel_registerName("enrollOperation:finishedWithIdentity:"), i);
	}
	op_tell_number(me, sel_registerName("operation:finishedWithReason:"), 0);
}

static void
op_run_pass(id me)
{
	int pass = [objc_getAssociatedObject(me, k_pass) intValue] + 1;
	objc_setAssociatedObject(me, k_pass, @(pass), OBJC_ASSOCIATION_RETAIN);
	enrolled_forget();
	(void)engine_enrolled();
	int s = engine_connect();
	if (s < 0) {
		say("pearl: enrol pass %d: no face engine", pass);
		op_tell_number(me, sel_registerName("enrollOperation:failedWithReason:"), 1);
		return;
	}
	op_set_socket(me, s);
	enrolling++;
	const char *req = pass == 1 ? "ENROLL FACES\n" : "ENROLL APPEND FACES\n";
	send(s, req, strlen(req), 0);
	say("pearl: enrol pass %d started (%s)", pass, pass == 1 ? "ENROLL" : "ENROLL APPEND");
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *line;
		BOOL done = NO;
		int grid[3][3] = { { 0 } };
		while ((line = engine_line(s))) {
			unsigned long k = 0, of = 0;
			int found = 0;
			double yaw = 0, pitch = 0, roll = 0, width = 0;
			if (sscanf(line.UTF8String, "FACE %d %lf %lf %lf %lf", &found, &yaw, &pitch, &roll, &width) == 5) {
				Class F = objc_getClass("BKFaceDetectStateInfo");
				id info = [F instancesRespondToSelector:@selector(initWithPresenceState:)]
				    ? [(id<DarwinFaceRuntime>)[F alloc] initWithPresenceState:found != 0]
				    : [[F alloc] init];
				@try {
					[info setValue:@(found != 0) forKey:@"faceDetected"];
					if (found) {
						[info setValue:@(yaw * 180 / M_PI) forKey:@"yaw"];
						[info setValue:@(-pitch * 180 / M_PI) forKey:@"pitch"];
						[info setValue:@(roll * 180 / M_PI) forKey:@"roll"];
						[info setValue:@(width > 0 ? 300.0 * 0.45 / width : 0) forKey:@"distance"];
						[info setValue:@(width > 0.75) forKey:@"tooCloseToCamera"];
						[info setValue:@(width > 0 && width < 0.2) forKey:@"tooFarFromCamera"];
					}
				} @catch (NSException *e) {
					say("pearl: face info not filled: %s", e.reason.UTF8String ?: "?");
				}
				if (info) {
					op_tell(me, sel_registerName("operation:faceDetectStateChanged:"), info);
				}
			} else if (sscanf(line.UTF8String, "PROGRESS %lu %lu %lf %lf", &k, &of, &yaw, &pitch) >= 2 && of) {
				long long pc = (long long)(k * 100 / of);
				Class P = objc_getClass("BKEnrollPearlProgressInfo");
				id info = [P instancesRespondToSelector:@selector(initWithPercents:)]
				    ? [(id<DarwinFaceRuntime>)[P alloc] initWithPercents:pc]
				    : nil;
				int row = pitch < -0.12 ? 0 : pitch > 0.12 ? 2 : 1;
				int col = yaw < -0.12 ? 0 : yaw > 0.12 ? 2 : 1;
				if (grid[row][col] == 3) {
					static const int order[9][2] = { { 1, 1 }, { 0, 1 }, { 1, 2 }, { 2, 1 }, { 1, 0 },
					    { 0, 0 }, { 0, 2 }, { 2, 2 }, { 2, 0 } };
					for (int o = 0; o < 9; o++) {
						if (grid[order[o][0]][order[o][1]] != 3) {
							row = order[o][0];
							col = order[o][1];
							break;
						}
					}
				}
				grid[row][col] = 3;
				if (k >= of) {
					for (int r = 0; r < 3; r++) {
						for (int c = 0; c < 3; c++) {
							grid[r][c] = 3;
						}
					}
				}
				NSMutableArray *rows = [NSMutableArray array];
				for (int r = 0; r < 3; r++) {
					[rows addObject:@[ @(grid[r][0]), @(grid[r][1]), @(grid[r][2]) ]];
				}
				@try {
					[info setValue:rows forKey:@"enrolledPoses"];
				} @catch (NSException *e) {
					say("pearl: poses not set: %s", e.reason.UTF8String ?: "?");
				}
				say("pearl: enrol pass %d: %lld %%, pose row %d col %d", pass, pc, row, col);
				if (info) {
					op_tell(me, sel_registerName("enrollOperation:progressedWithInfo:"), info);
				}
				op_tell_number(me, sel_registerName("enrollOperation:percentCompleted:"), pc);
			} else if ([line hasPrefix:@"ENROLLED"]) {
				done = YES;
				break;
			} else {
				say("pearl: enrol pass %d: %s", pass, line.UTF8String);
				break;
			}
		}
		close(s);
		dispatch_async(dispatch_get_main_queue(), ^{
			op_set_socket(me, -1);
			enrolling--;
			enrolled_forget();
			if (!done) {
				op_tell_number(me, sel_registerName("enrollOperation:failedWithReason:"), 1);
				return;
			}
			say("pearl: enrol pass %d complete", pass);
			[ui_prefs() setObject:[NSDate date] forKey:@"enrolledAt"];
			set_unlock_enabled(YES, "a face was added");
			if (pass >= 2) {
				op_finish(me);
			}
		});
	});
}

static BOOL
op_start(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	id type = nil;
	@try {
		type = [self valueForKey:@"enrollmentType"];
	} @catch (NSException *x) {
	}
	say("pearl: -startWithError: (enrolment type %lld)", [type longLongValue]);
	if (e) {
		*e = nil;
	}
	op_set_socket(self, -1);
	objc_setAssociatedObject(self, k_pass, @0, OBJC_ASSOCIATION_RETAIN);
	op_run_pass(self);
	return YES;
}

static void
op_start_reply(id self, SEL _cmd, id reply)
{
	(void)self; (void)_cmd; (void)reply;
	say("pearl: -startWithReply: (not answered)");
}

static BOOL
op_suspend(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)self; (void)_cmd;
	say("pearl: -suspendWithError:");
	if (e) {
		*e = nil;
	}
	return YES;
}

static BOOL
op_resume(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	say("pearl: -resumeWithError: -> second scan");
	if (e) {
		*e = nil;
	}
	if (op_socket(self) < 0) {
		op_run_pass(self);
	}
	return YES;
}

static BOOL
op_complete(id self, SEL _cmd, NSError *__autoreleasing *e)
{
	(void)_cmd;
	say("pearl: -completeWithError:");
	if (e) {
		*e = nil;
	}
	op_finish(self);
	return YES;
}

static void
op_cancel(id self, SEL _cmd)
{
	(void)_cmd;
	say("pearl: -cancel");
	int s = op_socket(self);
	if (s >= 0) {
		shutdown(s, SHUT_RDWR);
	}
}

static BOOL
make_enroll_class(Class base)
{
	if (objc_getClass("DarwinFaceEnrollOperation")) {
		return YES;
	}
	Class c = objc_allocateClassPair(base, "DarwinFaceEnrollOperation", 0);
	if (c == Nil) {
		return NO;
	}
	struct { const char *sel; IMP imp; } m[] = {
		{ "startWithError:", (IMP)op_start }, { "startWithReply:", (IMP)op_start_reply },
		{ "suspendWithError:", (IMP)op_suspend }, { "resumeWithError:", (IMP)op_resume },
		{ "completeWithError:", (IMP)op_complete }, { "cancel", (IMP)op_cancel },
	};
	int added = 0;
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		Method sup = class_getInstanceMethod(base, sel_registerName(m[i].sel));
		if (sup == NULL) {
			say("NOT FOUND: -[%s %s]", class_getName(base), m[i].sel);
			continue;
		}
		added += class_addMethod(c, sel_registerName(m[i].sel), m[i].imp, method_getTypeEncoding(sup));
	}
	objc_registerClassPair(c);
	say("enrol operation DarwinFaceEnrollOperation (subclass of %s): %d of 6 methods", class_getName(base), added);
	return YES;
}

/* ---- BiometricKit + Settings hook installation ---- */

static BOOL done_bk, done_bkui, done_pane;

static void
hook_biometrickit(void)
{
	Class pearl = objc_getClass("BKDevicePearl"), manager = objc_getClass("BKDeviceManager"), device = objc_getClass("BKDevice");
	if (done_bk || !pearl || !manager || !device) {
		return;
	}
	if (in_prefs && !objc_getClass("BKEnrollPearlOperation")) {
		return;
	}
	if (in_sb && !objc_getClass("BKMatchPearlOperation")) {
		return;
	}
	done_bk = YES;
	int before = hooks_done;
	if (in_prefs) {
		make_enroll_class(objc_getClass("BKEnrollPearlOperation"));
	}
	if (in_sb) {
		make_match_class(objc_getClass("BKMatchPearlOperation"));
		Class pres = objc_getClass("BKFaceDetectOperation") ?: objc_getClass("BKPresenceDetectOperation");
		if (pres) {
			make_presence_class(pres);
		}
	}
	replace_class(pearl, "deviceAvailableWithFailure:", (IMP)my_pearl_available, NULL);
	replace_class(manager, "availableDevicesWithFailure:", (IMP)my_devices_failure, &o_avail_failure);
	replace_class(manager, "availableDevices", (IMP)my_devices, &o_avail);
	replace_class(device, "deviceWithDescriptor:error:", (IMP)my_device_with, &o_dev_desc);
	say("BiometricKit: %d of 4 hooked", hooks_done - before);
}

static void
hook_settings(void)
{
	hook_biometrickit();
	Class ec = objc_getClass("BKUIPearlEnrollController"), handler = objc_getClass("BKUIFaceIDEnrollOperationsHandler");
	Class vc = objc_getClass("BKUIPearlEnrollViewController");
	if (!done_bkui && ec && handler && vc) {
		done_bkui = YES;
		int before = hooks_done;
		replace_class(ec, "isPearlAvailable", (IMP)my_pearl_avail_ui, NULL);
		replace_class(ec, "isPearlInterlocked", (IMP)my_no, NULL);
		Class jindo = objc_getClass("BKUIPearlJindoEnrollViewController");
		if (jindo) {
			replace_class(jindo, "alloc", (IMP)my_jindo_alloc, NULL);
			replace_class(jindo, "allocWithZone:", (IMP)my_jindo_alloc_zone, NULL);
		}
		replace(handler, "getAuthContextForCredentialError:", (IMP)my_auth1, &o_auth1);
		replace(handler, "getAuthContextForCredentialError:authContext:", (IMP)my_auth2, &o_auth2);
		Class audio = objc_getClass("BKUIPearlAudioSession");
		replace(audio, "scheduleBuffer:completionHandler:", (IMP)my_audio1, NULL);
		replace(audio, "scheduleBuffer:atTime:options:completionHandler:", (IMP)my_audio2, NULL);
		replace(audio, "play", (IMP)my_nothing, NULL);
		replace(objc_getClass("BKUIPearlPillContainerView"), "layoutSubviews", (IMP)my_ring_layout, &o_ring_layout);
		replace(objc_getClass("BKUIPearlPillView"), "layoutSubviews", (IMP)my_pill_layout, &o_pill_layout);
		replace(objc_getClass("BKUIPearlPillView"), "setState:animated:", (IMP)my_pill_state, &o_pill_state);
		replace(objc_getClass("BKUIPearlEnrollView"), "setBackgroundColor:", (IMP)my_enroll_bg, &o_enroll_bg);
		replace(objc_getClass("BKUIPearlInstructionView"), "setDarkMode:", (IMP)my_instr_dark, &o_instr_dark);
		replace(objc_getClass("BKUIPearlInstructionView"), "darkMode", (IMP)my_no, NULL);
		replace(vc, "_setState:animated:completion:", (IMP)my_vc_state, &o_vc_state);
		replace(vc, "_updateLeftBarButtonItem", (IMP)my_vc_left, &o_vc_left);
		replace(vc, "darkBackground", (IMP)my_no, NULL);
		replace(vc, "setDarkBackground:", (IMP)my_vc_setdark, &o_vc_setdark);
		replace(vc, "forceDarkBackground:animated:", (IMP)my_vc_forcedark, &o_vc_forcedark);
		replace(vc, "viewDidLayoutSubviews", (IMP)my_vc_layout, &o_vc_layout);
		say("BiometricKitUI: %d of %d hooked", hooks_done - before, jindo ? 21 : 19);
	}
	Class bio = objc_getClass("PABSBiometricController") ?: objc_getClass("PSUIBiometricController");
	Class pp = objc_getClass("PABSPearlPasscodeController") ?: objc_getClass("PSUIPearlPasscodeController");
	if (!done_pane && bio && pp) {
		done_pane = YES;
		int before = hooks_done;
		replace(bio, "storedBiometricTemplates", (IMP)my_stored, &o_stored);
		replace(bio, "fetchBiometricTemplateUUIDsWithCompletion:", (IMP)my_fetch, &o_fetch);
		replace(bio, "isTouchIDUnlockEnabled:", (IMP)my_unlock_get, &o_unlock_get);
		replace(bio, "isTouchIDForPurchasesEnabled:", (IMP)my_purch_get, &o_purch_get);
		replace(bio, "setTouchIDForPurchasesEnabled:specifier:", (IMP)my_purch_set, &o_purch_set);
		replace(bio, "safariAutoFillEnabled:", (IMP)my_fill_get, &o_fill_get);
		replace(bio, "setSafariAutoFillEnabled:specifier:", (IMP)my_fill_set, &o_fill_set);
		replace(bio, "setBiometricUnlockEnabled:specifier:", (IMP)my_unlock_set, &o_unlock_set);
		replace(pp, "setBiometricUnlockEnabled:specifier:", (IMP)my_unlock_set, &o_unlock_set_pearl);
		replace(pp, "isEnrollmentAvailable", (IMP)my_enroll_avail, &o_enroll_avail);
		replace(pp, "isEnrolled", (IMP)my_enrolled, &o_enrolled);
		replace(pp, "deleteAllIdentities", (IMP)my_delete_all, &o_delete_all);
		replace(pp, "deleteFaceIDIdentitiesCheckWithSpecifier:", (IMP)my_delete_check, &o_delete_check);
		say("Face ID & Passcode pane (%s / %s): %d of 13 hooked", class_getName(bio), class_getName(pp), hooks_done - before);
		dispatch_async(dispatch_get_main_queue(), ^{
			void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_NOLOAD);
			Boolean (*mg_bool)(CFStringRef) = mg ? (Boolean (*)(CFStringRef))dlsym(mg, "MGGetBoolAnswer") : NULL;
			if (mg_bool == NULL) {
				say("pane: MobileGestalt not loaded");
			} else {
				say("pane: MobileGestalt PearlIDCapability=%s TouchIDCapability=%s",
				    mg_bool(CFSTR("PearlIDCapability")) ? "YES" : "NO",
				    mg_bool(CFSTR("TouchIDCapability")) ? "YES" : "NO");
			}
		});
	}
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh; (void)slide;
	if (in_sb) {
		hook_springboard();
	} else if (!(done_bk && done_bkui && done_pane)) {
		hook_settings();
	}
}

__attribute__((constructor)) static void
darwin_faceid_init(void)
{
	in_sb = strcmp(getprogname(), "SpringBoard") == 0;
	in_prefs = strcmp(getprogname(), "Preferences") == 0;
	if (!in_sb && !in_prefs) {
		return;
	}
	if (access(TWEAK_LEGACY, F_OK) == 0) {
		say("EnableFaceID tweak is installed: standing aside");
		return;
	}
	@autoreleasepool {
		dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_LAZY);
		standin = [DarwinFacePearlStandIn alloc];
		if (in_prefs) {
			dlopen("/System/Library/PrivateFrameworks/BiometricKitUI.framework/BiometricKitUI", RTLD_LAZY);
			hook_settings();
			_dyld_register_func_for_add_image(image_added);
			say("ready (libdarwin-faceid): Face ID pane backed by faceunlockd");
			return;
		}
		int blank_tok, ui_tok;
		notify_register_dispatch("com.apple.springboard.hasBlankedScreen", &blank_tok, dispatch_get_main_queue(), ^(int t) {
			uint64_t blanked = 0;
			notify_get_state(t, &blanked);
			if (blanked) {
				sb_cancel_scan();
			}
		});
		notify_register_dispatch(UI_CHANGED, &ui_tok, dispatch_get_main_queue(), ^(int t) {
			(void)t;
			sb_sync_enrollment("ui-changed");
		});
		hook_springboard();
		_dyld_register_func_for_add_image(image_added);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			sb_sync_enrollment("boot-3s");
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8LL * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			sb_sync_enrollment("boot-8s");
		});
		say("ready (libdarwin-faceid): native BiometricKit bridge (passcode %s)", find_passcode() ? "found" : "pending");
	}
}
