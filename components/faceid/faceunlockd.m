/*
 * faceunlockd: root Face ID matching and enrolment daemon (/darwin/bin/faceunlockd,
 * launchd job com.darwin.faceunlockd). Ported from melvincarroz/ios-hyper and adapted for
 * /dev/darwin-camera and SM7125 OV16A1Q front camera.
 *
 * Opens the front camera only during an active SCAN or ENROLL request from SpringBoard or
 * Settings (peer executable path checked via LOCAL_PEERPID + proc_pidpath). Never unlocks
 * anything itself: replies MATCH / NOMATCH to SpringBoard, which gates unlock through
 * libdarwin-passcode's EnablePasscodeUnlockByFace. Faceprints stay in STORE_PATH (0600 root).
 *
 * Pipeline: RAW10 front frames from /dev/darwin-camera -> 512x384 greyscale -> rotated upright
 * by CoreGraphics -> CPU Vision face detector (default anodv4/v5 with LegacyFaceCore fallback)
 * -> VNCreateFaceprintRequest (revision 3737841667, 128 floats) -> cosine similarity.
 *
 * Protocol (line-oriented UNIX stream socket):
 *   SCAN <ms> [FACES]       -> [FACE 1|0 ...] MATCH <score> | NOMATCH <best> | NOFACE | NOTENROLLED | ERROR <why>
 *   ENROLL [APPEND] [FACES] -> [FACE ...] PROGRESS <k> <N> <yaw> <pitch> ... ENROLLED <N> | ERROR <why>
 *   RESET                -> OK
 *   STATUS               -> STATUS <prints> <threshold>
 */
#import <objc/message.h>
#import <objc/runtime.h>
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Vision/Vision.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#include "board/camera.h"

#define SOCKET_PATH     "/var/run/com.darwin.faceunlockd.sock"
#define STORE_PATH      "/var/mobile/Library/Preferences/com.darwin.faceunlock.plist"
#define SELFTEST_MARK   "/var/run/com.darwin.faceunlockd.selftest"
#define OUT_W           512
#define OUT_H           384
#define PRINT_FLOATS    128
#define DEFAULT_THRESH  0.90
#define WANT_REVISION   3737841667UL    /* VNCreateFaceprintRequest private revision 0xDECAF003 */

int proc_pidpath(int pid, void *buffer, uint32_t buffersize);
#ifndef LOCAL_PEERPID
#define LOCAL_PEERPID   0x002
#endif
#ifndef SOL_LOCAL
#define SOL_LOCAL       0
#endif

static void
say(const char *fmt, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	n = n > (int)sizeof(line) - 2 ? (int)sizeof(line) - 2 : n;
	line[n++] = '\n';
	static int console = -2;
	if (console == -2) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	}
	if (console >= 0) {
		write(console, "faceunlockd: ", 13);
		write(console, line, (size_t)n);
	}
}

static double
ms_since(uint64_t t)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)(mach_absolute_time() - t) * tb.numer / tb.denom / 1e6;
}

static const char *
err_text(NSError *e, char *buf, size_t size)
{
	if (e == nil) {
		snprintf(buf, size, "no error object");
	} else {
		snprintf(buf, size, "%s %ld: %s", e.domain.UTF8String ?: "?", (long)e.code, e.localizedDescription.UTF8String ?: "?");
	}
	return buf;
}

/* ---- RAW10 downscale to 512x384 greyscale ------------------------------------------------------------------------------ */

static BOOL
shrink(const struct darwin_camera_frame *h, const uint8_t *px, uint8_t *out, double *mean_out)
{
	static uint16_t lin[OUT_W * OUT_H];
	const unsigned bx = h->width / OUT_W, by = h->height / OUT_H;
	const unsigned g0 = (h->bayer == 0 || h->bayer == 3) ? 1 : 0, g1 = 1 - g0;
	const int black = (int)(h->black >> 2);
	uint32_t hist[256] = { 0 };
	uint64_t sum = 0;

	if (bx < 2 || by < 2 || h->format != 1) {
		return NO;
	}
	for (unsigned oy = 0; oy < OUT_H; oy++) {
		for (unsigned ox = 0; ox < OUT_W; ox++) {
			unsigned r = oy * by, c = ox * bx, acc = 0;
			const unsigned rr[4] = { r, r + 1, r + by / 2, r + by / 2 + 1 };
			const unsigned cc[4] = { c + g0, c + g1, c + bx / 2 + g0, c + bx / 2 + g1 };
			for (int k = 0; k < 4; k++) {
				unsigned x = cc[k];
				acc += px[(size_t)rr[k] * h->stride + (x / 4) * 5 + (x % 4)];
			}
			int v = (int)(acc / 4) - black;
			v = v < 0 ? 0 : v > 255 ? 255 : v;
			lin[oy * OUT_W + ox] = (uint16_t)v;
			hist[v]++;
			sum += (uint64_t)v;
		}
	}
	const uint32_t n = OUT_W * OUT_H;
	if (mean_out != NULL) {
		*mean_out = (double)sum / (double)n;
	}
	uint32_t cum = 0;
	int lo = 0, hi = 255;
	for (int i = 0; i < 256; i++) {
		cum += hist[i];
		if (cum < n / 100) {
			lo = i;
		}
		if (cum <= n - n / 100) {
			hi = i;
		}
	}
	if (hi <= lo) {
		hi = lo + 1;
	}
	uint8_t lut[256];
	for (int i = 0; i < 256; i++) {
		double t = (double)(i - lo) / (hi - lo);
		t = t < 0 ? 0 : t > 1 ? 1 : t;
		lut[i] = (uint8_t)lrint(255.0 * pow(t, 1 / 2.2));
	}
	for (uint32_t i = 0; i < n; i++) {
		out[i] = lut[lin[i]];
	}
	return YES;
}

static int turn;
static BOOL turn_seeded;

static CVPixelBufferRef
upright_buffer(const uint8_t *grey)
{
	const size_t w = OUT_W, h = OUT_H, bw = h, bh = w;
	CVPixelBufferRef pb = NULL;

	if (CVPixelBufferCreate(NULL, bw, bh, kCVPixelFormatType_32BGRA, NULL, &pb) != kCVReturnSuccess) {
		return NULL;
	}
	CGColorSpaceRef gs = CGColorSpaceCreateDeviceGray();
	CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, grey, w * h, NULL);
	CGImageRef img = CGImageCreate(w, h, 8, 8, w, gs, kCGImageAlphaNone, dp, NULL, false, kCGRenderingIntentDefault);
	CVPixelBufferLockBaseAddress(pb, 0);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef cx = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(pb), bw, bh, 8, CVPixelBufferGetBytesPerRow(pb), cs,
	    kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
	if (cx != NULL) {
		if (turn == 0) {
			CGContextTranslateCTM(cx, (CGFloat)h, 0);
			CGContextRotateCTM(cx, M_PI_2);
		} else {
			CGContextTranslateCTM(cx, 0, (CGFloat)w);
			CGContextRotateCTM(cx, -M_PI_2);
		}
		CGContextDrawImage(cx, CGRectMake(0, 0, w, h), img);
		CGContextRelease(cx);
	}
	CGColorSpaceRelease(cs);
	CVPixelBufferUnlockBaseAddress(pb, 0);
	CGImageRelease(img);
	CGDataProviderRelease(dp);
	CGColorSpaceRelease(gs);
	return pb;
}

/* ---- Vision ------------------------------------------------------------------------------------------------------------- */

static NSArray *
private_revisions(Class c)
{
	NSMutableArray *a = [NSMutableArray array];
	static const char *const names[] = { "privateRevisionsSet", "supportedPrivateRevisions" };

	for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
		SEL s = sel_registerName(names[k]);
		id set = [c respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(c, s) : nil;
		if ([set isKindOfClass:NSIndexSet.class]) {
			[(NSIndexSet *)set enumerateIndexesWithOptions:NSEnumerationReverse usingBlock:^(NSUInteger i, BOOL *stop) {
				(void)stop;
				if (![a containsObject:@(i)]) {
					[a addObject:@(i)];
				}
			}];
		}
	}
	return a;
}

static NSString *
revision_name(Class c, NSUInteger rev)
{
	SEL s = sel_registerName("descriptionForPrivateRevision:");
	id d = nil;

	@try {
		d = [c respondsToSelector:s] ? ((id (*)(id, SEL, NSUInteger))objc_msgSend)(c, s, rev) : nil;
	} @catch (NSException *e) {
		d = nil;
	}
	return [d isKindOfClass:NSString.class] ? d : @"?";
}

static BOOL
set_revision(VNRequest *rq, NSUInteger rev, NSError *__autoreleasing *e)
{
	SEL s = sel_registerName("setRevision:error:");

	@try {
		return [rq respondsToSelector:s] &&
		    ((BOOL (*)(id, SEL, NSUInteger, NSError *__autoreleasing *))objc_msgSend)(rq, s, rev, e);
	} @catch (NSException *x) {
		return NO;
	}
}

static NSUInteger detector_rev;
static BOOL detector_fixed;

static NSUInteger
legacy_detector(void)
{
	static NSUInteger found;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		Class c = VNDetectFaceRectanglesRequest.class;
		for (NSNumber *r in private_revisions(c)) {
			if ([revision_name(c, r.unsignedIntegerValue) rangeOfString:@"FaceCore"].location != NSNotFound) {
				found = r.unsignedIntegerValue;
				break;
			}
		}
		say("vision: legacy FaceCore detector is %s%lu", found ? "revision " : "not present ", (unsigned long)found);
	}
	return found;
}

static VNDetectFaceRectanglesRequest *
detector_request(NSUInteger rev)
{
	VNDetectFaceRectanglesRequest *rq = [[VNDetectFaceRectanglesRequest alloc] init];
	rq.usesCPUOnly = YES;
	NSError *e = nil;

	if (rev && !set_revision(rq, rev, &e)) {
		return nil;
	}
	return rq;
}

static NSArray *
detect(CVPixelBufferRef pb, NSUInteger rev, NSError *__autoreleasing *why)
{
	VNDetectFaceRectanglesRequest *rq = detector_request(rev);
	if (rq == nil) {
		return nil;
	}
	VNImageRequestHandler *hd = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb orientation:kCGImagePropertyOrientationUp
	    options:@{}];
	NSError *e = nil;
	BOOL ok = NO;
	@try {
		ok = [hd performRequests:@[ rq ] error:&e];
	} @catch (NSException *x) {
		ok = NO;
	}
	if (!ok) {
		if (why) {
			*why = e;
		}
		return nil;
	}
	return rq.results ?: @[];
}

static VNFaceObservation *
find_face(CVPixelBufferRef pb)
{
	VNFaceObservation *face = nil;

	@autoreleasepool {
		NSError *e = nil;
		NSArray *faces = detect(pb, detector_rev, &e);
		if (faces == nil && !detector_fixed) {
			char b[240];
			NSUInteger legacy = legacy_detector();
			say("vision: face detector %lu failed (%s)%s", (unsigned long)detector_rev, err_text(e, b, sizeof(b)),
			    legacy && detector_rev != legacy ? ": switching to legacy FaceCore" : "");
			detector_fixed = YES;
			if (legacy && detector_rev != legacy) {
				detector_rev = legacy;
				faces = detect(pb, detector_rev, NULL);
			}
		} else if (faces != nil && !detector_fixed) {
			detector_fixed = YES;
			say("vision: face detector %lu works", (unsigned long)detector_rev);
		}
		for (VNFaceObservation *f in faces) {
			if (!face || f.boundingBox.size.width * f.boundingBox.size.height >
			    face.boundingBox.size.width * face.boundingBox.size.height) {
				face = f;
			}
		}
	}
	return face;
}

static NSUInteger fp_revision;

static VNImageBasedRequest *
faceprint_request(void)
{
	static NSArray *cands;
	Class C = NSClassFromString(@"VNCreateFaceprintRequest");

	if (!C) {
		return nil;
	}
	if (!cands) {
		NSMutableArray *a = [NSMutableArray arrayWithObject:@(WANT_REVISION)];
		for (NSNumber *r in private_revisions(C)) {
			if (r.unsignedIntegerValue != WANT_REVISION) {
				[a addObject:r];
			}
		}
		cands = a;
	}
	for (NSNumber *r in cands) {
		VNImageBasedRequest *rq = [[C alloc] init];
		NSError *se = nil;
		if (set_revision(rq, r.unsignedIntegerValue, &se)) {
			if (fp_revision != r.unsignedIntegerValue) {
				fp_revision = r.unsignedIntegerValue;
				say("faceprint revision %lu (%s)", (unsigned long)fp_revision, revision_name(C, fp_revision).UTF8String);
			}
			rq.usesCPUOnly = YES;
			return rq;
		}
	}
	return nil;
}

static NSData *
faceprint(CVPixelBufferRef pb, VNFaceObservation *face, NSError *__autoreleasing *why)
{
	NSData *out = nil;

	@autoreleasepool {
		VNImageBasedRequest *rq = faceprint_request();
		if (!rq) {
			return nil;
		}
		@try {
			[rq setValue:@[ face ] forKey:@"inputFaceObservations"];
			VNImageRequestHandler *hd = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb
			    orientation:kCGImagePropertyOrientationUp options:@{}];
			NSError *e = nil;
			if (![hd performRequests:@[ rq ] error:&e]) {
				if (why) {
					*why = e;
				}
				return nil;
			}
			id r = rq.results.firstObject, fp = nil;
			if ([r respondsToSelector:@selector(faceprint)]) {
				fp = [r performSelector:@selector(faceprint)];
			}
			if (!fp || ![fp respondsToSelector:@selector(descriptorData)]) {
				return nil;
			}
			NSData *d = [fp valueForKey:@"descriptorData"];
			NSUInteger count = [[fp valueForKey:@"elementCount"] unsignedIntegerValue];
			if (count != PRINT_FLOATS || ![d isKindOfClass:NSData.class] || d.length != count * sizeof(float)) {
				say("faceprint of %lu values, %lu bytes: expected %d floats", (unsigned long)count,
				    (unsigned long)d.length, PRINT_FLOATS);
				return nil;
			}
			float v[PRINT_FLOATS];
			memcpy(v, d.bytes, sizeof(v));
			double n2 = 0;
			for (int i = 0; i < PRINT_FLOATS; i++) {
				n2 += (double)v[i] * v[i];
			}
			if (!(n2 > 0)) {
				return nil;
			}
			float inv = (float)(1 / sqrt(n2));
			for (int i = 0; i < PRINT_FLOATS; i++) {
				v[i] *= inv;
			}
			out = [NSData dataWithBytes:v length:sizeof(v)];
		} @catch (NSException *x) {
			say("faceprint threw: %s", x.reason.UTF8String ?: "?");
			out = nil;
		}
	}
	return out;
}

static double
cosine(NSData *a, NSData *b)
{
	const float *x = a.bytes, *y = b.bytes;
	double s = 0;

	for (int i = 0; i < PRINT_FLOATS; i++) {
		s += (double)x[i] * y[i];
	}
	return s;
}

/* ---- faceprint store (root, 0600) --------------------------------------------------------------------------------------- */

static NSMutableArray *prints;
static double threshold = DEFAULT_THRESH;
static NSUInteger store_revision;

static void
load_store(void)
{
	NSData *data = [NSData dataWithContentsOfFile:@STORE_PATH];
	id d = data.length ? [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL] : nil;

	prints = [NSMutableArray array];
	if (![d isKindOfClass:NSDictionary.class]) {
		d = @{};
	}
	id list = d[@"prints"];
	for (id p in [list isKindOfClass:NSArray.class] ? list : @[]) {
		if ([p isKindOfClass:NSData.class] && [p length] == PRINT_FLOATS * sizeof(float)) {
			[prints addObject:p];
		}
	}
	threshold = [d[@"threshold"] isKindOfClass:NSNumber.class] ? [d[@"threshold"] doubleValue] : DEFAULT_THRESH;
	if (threshold < 0.5 || threshold > 0.999) {
		threshold = DEFAULT_THRESH;
	}
	store_revision = [d[@"revision"] isKindOfClass:NSNumber.class] ? [d[@"revision"] unsignedIntegerValue] : 0;
	struct stat st;
	if (stat(STORE_PATH, &st) == 0 && (st.st_mode & 0777) != 0600) {
		chmod(STORE_PATH, 0600);
	}
}

static BOOL
save_store(void)
{
	NSMutableDictionary *d = [@{ @"prints": prints, @"threshold": @(threshold) } mutableCopy];
	if (fp_revision) {
		d[@"revision"] = @(fp_revision);
	}
	NSData *data = [NSPropertyListSerialization dataWithPropertyList:d format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
	const char *tmp = STORE_PATH ".new";
	unlink(tmp);
	int fd = data ? open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600) : -1;
	BOOL ok = NO;
	if (fd >= 0) {
		ok = fchmod(fd, 0600) == 0 && write(fd, data.bytes, data.length) == (ssize_t)data.length && fsync(fd) == 0;
		close(fd);
		ok = ok && rename(tmp, STORE_PATH) == 0;
	}
	if (!ok) {
		say("the store cannot be written: %s", strerror(errno));
		unlink(tmp);
	} else {
		store_revision = fp_revision;
	}
	return ok;
}

static BOOL
prints_usable(void)
{
	NSUInteger made = store_revision ? store_revision : WANT_REVISION;
	if (prints.count && fp_revision && made != fp_revision) {
		static BOOL said;
		if (!said) {
			said = YES;
			say("enrolled prints use faceprint revision %lu, Vision gives %lu: set up Face ID again",
			    (unsigned long)made, (unsigned long)fp_revision);
		}
		return NO;
	}
	return prints.count > 0;
}

/* ---- front camera (/dev/darwin-camera) --------------------------------------------------------------------------------- */

static uint32_t last_e, last_g;

struct camera {
	int fd;
	uint8_t *buf;
	size_t size;
	int frames;
	uint32_t want;
};

static BOOL
camera_open(struct camera *c)
{
	memset(c, 0, sizeof(*c));
	c->want = 1;    /* default front index on miatoll; updated dynamically from frame header */
	c->fd = open(DARWIN_CAMERA_DEVICE, O_RDWR);
	if (c->fd < 0) {
		say("camera: %s: %s", DARWIN_CAMERA_DEVICE, strerror(errno));
		return NO;
	}
	struct darwin_camera_frame h;
	for (int tries = 0; tries < 4; tries++) {
		ssize_t r = read(c->fd, &h, sizeof(h));
		if (r == (ssize_t)sizeof(h) && memcmp(h.magic, DARWIN_CAMERA_MAGIC, 8) == 0) {
			if (h.darwin_front != DARWIN_CAMERA_NONE) {
				c->want = h.darwin_front;
			}
			break;
		}
		if (!(r < 0 && errno == EAGAIN)) {
			break;
		}
	}
	struct darwin_camera_command sc = { .command = DARWIN_CAMERA_SENSOR, .a = c->want, .b = ~0u };
	if (write(c->fd, &sc, sizeof(sc)) != (ssize_t)sizeof(sc)) {
		say("camera: front camera %u refused: %s", c->want, strerror(errno));
	}
	return YES;
}

static void
camera_close(struct camera *c)
{
	if (c->fd >= 0) {
		close(c->fd);
	}
	free(c->buf);
	c->fd = -1;
	c->buf = NULL;
}

static void
adjust_ae(struct camera *c, const struct darwin_camera_frame *fh, double mean_luma)
{
	if (!fh->exposure_lines || !fh->gain || !fh->gain_unity || !fh->frame_lines_min) {
		return;
	}
	if (mean_luma >= 32.0 && mean_luma <= 195.0) {
		return;
	}
	double target = 95.0;
	double cur = mean_luma < 4.0 ? 4.0 : mean_luma;
	double ratio = target / cur;
	if (ratio > 2.2) ratio = 2.2;
	if (ratio < 0.45) ratio = 0.45;
	/* Damp step so exposure converges smoothly without oscillating. */
	ratio = 1.0 + (ratio - 1.0) * 0.6;
	double total = (double)fh->exposure_lines * (double)fh->gain * ratio;
	uint32_t max_lines = fh->frame_lines_min > fh->margin ? fh->frame_lines_min - fh->margin : fh->frame_lines_min;
	if (max_lines < 8) max_lines = 8;
	uint32_t g_min = fh->gain_unity;
	uint32_t g_max = fh->gain_max > g_min ? fh->gain_max : g_min;
	double lines_f = total / (double)g_min;
	uint32_t new_lines, new_gain;
	if (lines_f <= (double)max_lines) {
		new_lines = lines_f < 8.0 ? 8u : (uint32_t)lrint(lines_f);
		new_gain = g_min;
	} else {
		new_lines = max_lines;
		double gain_f = total / (double)new_lines;
		new_gain = gain_f > (double)g_max ? g_max : gain_f < (double)g_min ? g_min : (uint32_t)lrint(gain_f);
	}
	struct darwin_camera_command ec = { .command = DARWIN_CAMERA_EXPOSURE, .a = new_lines, .b = new_gain, .c = 0 };
	(void)write(c->fd, &ec, sizeof(ec));
}

static BOOL
camera_frame(struct camera *c, uint8_t *grey, BOOL run_ae)
{
	int waits = 0, others = 0;

	for (;;) {
		struct darwin_camera_frame h;
		ssize_t r = read(c->fd, &h, sizeof(h));
		if (r < 0 && errno == EAGAIN) {
			if (++waits > 5) {
				say("camera: no frame for %d s", waits);
				return NO;
			}
			continue;
		}
		if (r != (ssize_t)sizeof(h) || memcmp(h.magic, DARWIN_CAMERA_MAGIC, 8) || h.header_bytes < sizeof(h)) {
			return NO;
		}
		size_t want = h.header_bytes + (size_t)h.stride * h.height;
		if (want > c->size) {
			free(c->buf);
			c->buf = malloc(want);
			c->size = c->buf ? want : 0;
			if (!c->buf) {
				return NO;
			}
		}
		r = read(c->fd, c->buf, want);
		if (r < 0 && errno == EAGAIN) {
			if (++waits > 5) {
				return NO;
			}
			continue;
		}
		if (r != (ssize_t)want) {
			return NO;
		}
		const struct darwin_camera_frame *fh = (const void *)c->buf;
		if (fh->sensor != c->want) {
			if (++others > 90) {
				say("camera: frames remain sensor %u, not front (%u)", fh->sensor, c->want);
				return NO;
			}
			continue;
		}
		if (!turn_seeded) {
			turn_seeded = YES;
			turn = fh->upside_down ? 1 : 0;
		}
		if (++c->frames == 1 && last_e && run_ae) {
			struct darwin_camera_command ec = { .command = DARWIN_CAMERA_EXPOSURE, .a = last_e, .b = last_g, .c = 0 };
			(void)write(c->fd, &ec, sizeof(ec));
		}
		double mean_luma = 100.0;
		if (!shrink(fh, c->buf + fh->header_bytes, grey, &mean_luma)) {
			say("camera: %ux%u format %u unusable", fh->width, fh->height, fh->format);
			return NO;
		}
		if (run_ae) {
			adjust_ae(c, fh, mean_luma);
		}
		return YES;
	}
}

static void
remember_exposure(struct camera *c)
{
	const struct darwin_camera_frame *fh = (const void *)c->buf;
	if (fh && fh->exposure_lines) {
		last_e = fh->exposure_lines;
		last_g = fh->gain;
	}
}

static int no_face_run;
static BOOL turn_known;

static void
face_seen(BOOL seen)
{
	if (seen) {
		no_face_run = 0;
		if (!turn_known) {
			turn_known = YES;
			say("faces upright with turn %s", turn == 0 ? "left (90 CCW)" : "right (90 CW)");
		}
	} else if (!turn_known && ++no_face_run >= 8) {
		no_face_run = 0;
		turn ^= 1;
	}
}

/* ---- client protocol ---------------------------------------------------------------------------------------------------- */

static BOOL
client_gone(int s)
{
	struct pollfd p = { .fd = s, .events = POLLIN };
	if (poll(&p, 1, 0) <= 0) {
		return NO;
	}
	char ch;
	ssize_t r = recv(s, &ch, 1, MSG_PEEK | MSG_DONTWAIT);
	return r == 0 || (p.revents & (POLLHUP | POLLERR));
}

static BOOL
reply(int s, const char *fmt, ...)
{
	char line[200];
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return NO;
	}
	n = n > (int)sizeof(line) - 2 ? (int)sizeof(line) - 2 : n;
	line[n++] = '\n';
	return send(s, line, (size_t)n, 0) == n;
}

static void
do_scan(int s, int ms, BOOL report_faces)
{
	if (!faceprint_request()) {
		reply(s, "ERROR no faceprint");
		return;
	}
	if (!prints_usable()) {
		reply(s, "NOTENROLLED");
		return;
	}
	ms = ms < 500 ? 500 : ms > 10000 ? 10000 : ms;
	struct camera c;
	if (!camera_open(&c)) {
		reply(s, "ERROR camera");
		return;
	}
	static uint8_t grey[OUT_W * OUT_H];
	uint64_t t0 = mach_absolute_time();
	double best = -1;
	int faces = 0, prints_made = 0;
	BOOL matched = NO, present = NO;
	while (ms_since(t0) < ms && !client_gone(s)) {
		if (!camera_frame(&c, grey, YES)) {
			break;
		}
		@autoreleasepool {
			CVPixelBufferRef pb = upright_buffer(grey);
			VNFaceObservation *face = pb ? find_face(pb) : nil;
			face_seen(face != nil);
			BOOL in_view = face != nil && face.boundingBox.size.width >= 0.15;
			if (report_faces && in_view != present) {
				present = in_view;
				reply(s, "FACE %d", present ? 1 : 0);
			}
			if (in_view) {
				faces++;
				remember_exposure(&c);
				NSError *e = nil;
				NSData *fp = faceprint(pb, face, &e);
				if (fp) {
					prints_made++;
				} else if (faces == 1) {
					char b[240];
					say("scan: no faceprint (%s)", err_text(e, b, sizeof(b)));
				}
				for (NSData *p in fp ? prints : @[]) {
					double sc = cosine(fp, p);
					best = sc > best ? sc : best;
				}
				matched = best >= threshold;
			}
			if (pb) {
				CVPixelBufferRelease(pb);
			}
		}
		if (matched) {
			break;
		}
	}
	camera_close(&c);
	say("scan: %s, best %.3f (threshold %.2f), %d frames, %d faces, %d prints, %.0f ms", matched ? "MATCH" : faces ? "no match" :
	    "no face", best, threshold, c.frames, faces, prints_made, ms_since(t0));
	if (matched) {
		reply(s, "MATCH %.3f", best);
	} else if (faces) {
		reply(s, "NOMATCH %.3f", best);
	} else {
		reply(s, "NOFACE");
	}
}

#define ENROLL_ANGLES   8
#define MIN_TURN        0.08
#define ANGLE_WAIT      1500

static void
do_enroll(int s, BOOL append, BOOL faces)
{
	if (!faceprint_request()) {
		reply(s, "ERROR no faceprint");
		return;
	}
	if (append && !prints_usable()) {
		append = NO;
	}
	struct camera c;
	if (!camera_open(&c)) {
		reply(s, "ERROR camera");
		return;
	}
	static uint8_t grey[OUT_W * OUT_H];
	NSMutableArray *got = [NSMutableArray array];
	double yaws[ENROLL_ANGLES], pitches[ENROLL_ANGLES];
	double cx0 = -1, cy0 = -1, last_print = 0;
	BOOL said_noprint = NO;
	int faces_seen = 0;
	uint64_t t0 = mach_absolute_time();

	say("enroll: start (append %d, faces %d)", append, faces);
	while (got.count < ENROLL_ANGLES && ms_since(t0) < 45000 && !client_gone(s)) {
		/* During enrolment cameracaptured may drive the preview and AE simultaneously; allow mild AE only if needed. */
		if (!camera_frame(&c, grey, YES)) {
			break;
		}
		@autoreleasepool {
			CVPixelBufferRef pb = upright_buffer(grey);
			VNFaceObservation *face = pb ? find_face(pb) : nil;
			face_seen(face != nil);
			if (face) {
				faces_seen++;
			}
			BOOL have_pose = face.yaw != nil;
			double yaw = face.yaw ? face.yaw.doubleValue : 0;
			double pitch = face.pitch ? face.pitch.doubleValue : 0;
			double roll = face.roll ? face.roll.doubleValue : 0;
			double width = face ? face.boundingBox.size.width : 0;
			if (face && !have_pose) {
				double cx = CGRectGetMidX(face.boundingBox), cy = CGRectGetMidY(face.boundingBox);
				if (cx0 < 0) {
					cx0 = cx;
					cy0 = cy;
				}
				yaw = (cx - cx0) * 2.0;
				pitch = (cy0 - cy) * 2.0;
			}
			if (faces) {
				reply(s, "FACE %d %.3f %.3f %.3f %.3f", face != nil, yaw, pitch, roll, width);
			}
			if (face && width >= 0.15) {
				remember_exposure(&c);
				BOOL new_angle = YES;
				for (NSUInteger i = 0; i < got.count; i++) {
					if (hypot(yaw - yaws[i], pitch - pitches[i]) < MIN_TURN) {
						new_angle = NO;
					}
				}
				if (!new_angle && ms_since(t0) - last_print >= ANGLE_WAIT) {
					new_angle = YES;
				}
				NSError *e = nil;
				NSData *fp = new_angle ? faceprint(pb, face, &e) : nil;
				if (new_angle && !fp && !said_noprint) {
					char b[240];
					said_noprint = YES;
					say("enroll: no faceprint (%s)", err_text(e, b, sizeof(b)));
				}
				if (fp) {
					yaws[got.count] = yaw;
					pitches[got.count] = pitch;
					[got addObject:fp];
					last_print = ms_since(t0);
					reply(s, "PROGRESS %lu %d %.3f %.3f", (unsigned long)got.count, ENROLL_ANGLES, yaw, pitch);
				}
			}
			if (pb) {
				CVPixelBufferRelease(pb);
			}
		}
	}
	camera_close(&c);
	if (got.count < ENROLL_ANGLES) {
		say("enroll: %lu of %d angles (%d frames, %d faces), not kept", (unsigned long)got.count, ENROLL_ANGLES, c.frames,
		    faces_seen);
		reply(s, "ERROR %s", client_gone(s) ? "cancelled" : "not enough head angles");
		return;
	}
	float mean[PRINT_FLOATS] = { 0 };
	for (NSData *g in got) {
		const float *v = g.bytes;
		for (int i = 0; i < PRINT_FLOATS; i++) {
			mean[i] += v[i];
		}
	}
	double n2 = 0;
	for (int i = 0; i < PRINT_FLOATS; i++) {
		n2 += (double)mean[i] * mean[i];
	}
	for (int i = 0; i < PRINT_FLOATS; i++) {
		mean[i] = (float)(mean[i] / sqrt(n2 > 0 ? n2 : 1));
	}
	NSData *avg = [NSData dataWithBytes:mean length:sizeof(mean)];
	double worst = 1, pair_worst = 1;
	for (NSUInteger i = 0; i < got.count; i++) {
		double sc = cosine(got[i], avg);
		worst = sc < worst ? sc : worst;
		for (NSUInteger j = i + 1; j < got.count; j++) {
			double p = cosine(got[i], got[j]);
			pair_worst = p < pair_worst ? p : pair_worst;
		}
	}
	double to_first = 1;
	for (NSData *g in append ? got : @[]) {
		double best = -1;
		for (NSData *p in prints) {
			double sc = cosine(g, p);
			best = sc > best ? sc : best;
		}
		to_first = best < to_first ? best : to_first;
	}
	if (worst < 0.80 || pair_worst < 0.55 || to_first < 0.75) {
		say("enroll: prints disagree (avg %.3f, pair %.3f, first %.3f), not kept", worst, pair_worst, to_first);
		reply(s, "ERROR the face changed");
		return;
	}
	if (append) {
		[prints addObjectsFromArray:got];
	} else {
		prints = got;
	}
	BOOL ok = save_store();
	say("enroll: %lu prints kept (avg %.3f, pair %.3f, first %.3f), saved %d",
	    (unsigned long)prints.count, worst, pair_worst, to_first, ok);
	reply(s, ok ? "ENROLLED %lu" : "ERROR saving", (unsigned long)prints.count);
}

/* ---- peer access check -------------------------------------------------------------------------------------------------- */

static BOOL
allowed_peer(int s)
{
	pid_t pid = 0;
	socklen_t len = sizeof(pid);

	if (getsockopt(s, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) != 0 || pid <= 0) {
		return NO;
	}
	char path[1024] = { 0 };
	if (proc_pidpath(pid, path, sizeof(path)) <= 0) {
		return NO;
	}
	static const char *const ok[] = {
		"/System/Library/CoreServices/SpringBoard.app/SpringBoard",
		"/Applications/Preferences.app/Preferences",
	};
	for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		if (strcmp(path, ok[i]) == 0) {
			return YES;
		}
	}
	say("refused request from %s (pid %d)", path, pid);
	return NO;
}

static void
serve(int s)
{
	char line[64];
	size_t n = 0;

	while (n < sizeof(line) - 1) {
		ssize_t r = recv(s, line + n, 1, 0);
		if (r <= 0) {
			return;
		}
		if (line[n] == '\n') {
			break;
		}
		n++;
	}
	line[n] = 0;
	int ms = 0;
	if (sscanf(line, "SCAN %d", &ms) == 1) {
		do_scan(s, ms, strstr(line, " FACES") != NULL);
	} else if (strncmp(line, "ENROLL", 6) == 0 && (line[6] == 0 || line[6] == ' ')) {
		do_enroll(s, strstr(line, " APPEND") != NULL, strstr(line, " FACES") != NULL);
	} else if (strcmp(line, "RESET") == 0) {
		[prints removeAllObjects];
		save_store();
		say("reset: no face enrolled");
		reply(s, "OK");
	} else if (strcmp(line, "STATUS") == 0) {
		reply(s, "STATUS %lu %.2f", (unsigned long)(fp_revision && !prints_usable() ? 0 : prints.count), threshold);
	} else {
		reply(s, "ERROR unknown request");
	}
}

/* ---- one-time boot self-test in child process --------------------------------------------------------------------------- */

static int
selftest(void)
{
	@autoreleasepool {
		static uint8_t grey[OUT_W * OUT_H];
		memset(grey, 128, sizeof(grey));
		CVPixelBufferRef pb = upright_buffer(grey);
		if (!pb) {
			say("selftest: FAIL no picture buffer");
			return 1;
		}
		char b[240];
		int ok = 0;
		NSError *e = nil;
		NSArray *f = detect(pb, 0, &e);
		say("selftest: face detector (default): %s", f ? "ok" : err_text(e, b, sizeof(b)));
		ok |= f ? 1 : 0;
		NSUInteger legacy = legacy_detector();
		if (legacy) {
			e = nil;
			f = detect(pb, legacy, &e);
			say("selftest: face detector (legacy FaceCore %lu): %s", (unsigned long)legacy, f ? "ok" : err_text(e, b, sizeof(b)));
			ok |= f ? 2 : 0;
		}
		VNFaceObservation *fake = [VNFaceObservation observationWithBoundingBox:CGRectMake(0.25, 0.3, 0.5, 0.4)];
		e = nil;
		NSData *fp = fake ? faceprint(pb, fake, &e) : nil;
		say("selftest: faceprint (revision %lu): %s", (unsigned long)fp_revision,
		    fp ? "ok, 128 values" : e ? err_text(e, b, sizeof(b)) : "no print (no error on blank image)");
		ok |= fp ? 4 : 0;
		CVPixelBufferRelease(pb);
		say("selftest: %s (detector %s, faceprint %s)", (ok & 3) && fp_revision ? "PASS" : "FAIL",
		    ok & 1 ? "default" : ok & 2 ? "legacy" : "NONE", fp_revision ? (ok & 4 ? "ok" : "revision set") : "NONE");
		return (ok & 3) && fp_revision ? 0 : 1;
	}
}

static void
selftest_once(void)
{
	int fd = open(SELFTEST_MARK, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0) {
		return;
	}
	close(fd);
	char self[1024];
	uint32_t size = sizeof(self);
	if (_NSGetExecutablePath(self, &size) != 0) {
		return;
	}
	char *argv[] = { self, "selftest", NULL };
	extern char **environ;
	pid_t pid;
	if (posix_spawn(&pid, self, NULL, NULL, argv, environ) != 0) {
		say("selftest: not started: %s", strerror(errno));
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		int st = 0;
		if (waitpid(pid, &st, 0) == pid && WIFSIGNALED(st)) {
			say("selftest: CRASHED (signal %d): Vision failed (check Metal device or Vision models)", WTERMSIG(st));
		}
	});
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		signal(SIGPIPE, SIG_IGN);
		if (argc > 1 && strcmp(argv[1], "selftest") == 0) {
			return selftest();
		}
		load_store();
		unlink(SOCKET_PATH);
		int ls = socket(AF_UNIX, SOCK_STREAM, 0);
		struct sockaddr_un a = { .sun_family = AF_UNIX };
		strlcpy(a.sun_path, SOCKET_PATH, sizeof(a.sun_path));
		if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
			say("socket %s: %s", SOCKET_PATH, strerror(errno));
			return 1;
		}
		chmod(SOCKET_PATH, 0666);
		say("ready: %lu prints enrolled (revision %lu), threshold %.2f", (unsigned long)prints.count,
		    (unsigned long)store_revision, threshold);
		selftest_once();
		for (;;) {
			int s = accept(ls, NULL, NULL);
			if (s < 0) {
				if (errno != EINTR) {
					sleep(1);
				}
				continue;
			}
			struct timeval tv = { .tv_sec = 40 };
			setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			int on = 1;
			setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
			if (allowed_peer(s)) {
				@autoreleasepool {
					serve(s);
				}
			}
			close(s);
		}
	}
}
