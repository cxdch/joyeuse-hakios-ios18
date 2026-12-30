/*
 * mg_extra: patch selected CacheExtra keys in MobileGestalt's cache plist so Settings and
 * SpringBoard expose software Face ID ("Face ID & Passcode") on devices without a TrueDepth
 * SEP driver. Ported from melvincarroz/ios-hyper and kept minimal so island=0 is untouched.
 *
 *   mg_extra [-w SECONDS] faceid-boot   wait for MobileGestalt's cache, set PearlIDCapability
 *                                       when /darwin/bin/faceunlockd is present, and respring
 *                                       once only if MobileGestalt previously answered false.
 *   mg_extra show                       print current CacheExtra summary and PearlIDCapability.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
/* base64(MD5("MGCopyAnswerPearlIDCapability"))[:22] */
#define PEARL_KEY "8olRm6C1xqr7AJGpLRnpSw"
#define FACEID_ENGINE "/darwin/bin/faceunlockd"

static struct stat st;

static Boolean
mg_bool(CFStringRef key)
{
	static Boolean (*fn)(CFStringRef);
	if (fn == NULL) {
		void *h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
		if (h != NULL) {
			fn = (Boolean (*)(CFStringRef))dlsym(h, "MGGetBoolAnswer");
		}
	}
	return fn != NULL ? fn(key) : false;
}

static int
boot_arg_is(const char *name, const char *value)
{
	char args[1024] = "", want[96];
	size_t size = sizeof(args) - 1;

	snprintf(want, sizeof(want), "%s=%s", name, value);
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	for (char *p = args; (p = strstr(p, want)) != NULL; p++) {
		char end = p[strlen(want)];
		if ((p == args || p[-1] == ' ') && (end == 0 || end == ' ')) {
			return 1;
		}
	}
	return 0;
}

static CFPropertyListRef
load_plist(const char *path)
{
	FILE *f = fopen(path, "rb");
	CFPropertyListRef p = NULL;
	unsigned char *buf;
	long size;

	if (f == NULL) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = size > 0 ? malloc((size_t)size) : NULL;
	if (buf != NULL && fread(buf, 1, (size_t)size, f) == (size_t)size) {
		CFDataRef data = CFDataCreate(NULL, buf, size);
		p = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
		CFRelease(data);
	}
	free(buf);
	fclose(f);
	if (p != NULL && CFGetTypeID(p) != CFDictionaryGetTypeID()) {
		CFRelease(p);
		p = NULL;
	}
	return p;
}

static CFMutableDictionaryRef
load_cache(int wait)
{
	for (int t = 0;; t++) {
		CFMutableDictionaryRef cache = stat(CACHE, &st) == 0 && st.st_size > 0 ? (CFMutableDictionaryRef)load_plist(CACHE) : NULL;
		if (cache != NULL && CFDictionaryGetValue(cache, CFSTR("CacheData")) != NULL) {
			return cache;
		}
		if (cache != NULL) {
			CFRelease(cache);
		}
		if (t >= wait) {
			printf("mg_extra: no MobileGestalt cache at %s after %d s\n", CACHE, wait);
			return NULL;
		}
		sleep(1);
	}
}

static int
save_cache(CFMutableDictionaryRef cache)
{
	CFDataRef out = CFPropertyListCreateData(NULL, cache, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	char tmp[sizeof(CACHE) + 16];
	FILE *f;

	snprintf(tmp, sizeof(tmp), "%s.mg_extra", CACHE);
	f = out != NULL ? fopen(tmp, "wb") : NULL;
	if (f == NULL || fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), f) != (size_t)CFDataGetLength(out) ||
	    fclose(f) != 0) {
		printf("mg_extra: could not write %s: %s\n", tmp, strerror(errno));
		unlink(tmp);
		if (out != NULL) {
			CFRelease(out);
		}
		return 2;
	}
	CFRelease(out);
	chown(tmp, st.st_uid, st.st_gid);
	chmod(tmp, st.st_mode & 07777);
	if (rename(tmp, CACHE) != 0) {
		printf("mg_extra: could not replace cache: %s\n", strerror(errno));
		unlink(tmp);
		return 2;
	}
	return 0;
}

static CFMutableDictionaryRef
extra_of(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = (CFMutableDictionaryRef)CFDictionaryGetValue(cache, CFSTR("CacheExtra"));

	if (extra == NULL || CFGetTypeID(extra) != CFDictionaryGetTypeID()) {
		extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(cache, CFSTR("CacheExtra"), extra);
		CFRelease(extra);
	}
	return extra;
}

static void
respring(void)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *procs;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || (procs = malloc(size + 64 * sizeof(*procs))) == NULL) {
		return;
	}
	size += 64 * sizeof(*procs);
	if (sysctl(mib, 3, procs, &size, NULL, 0) == 0) {
		for (size_t k = 0; k < size / sizeof(*procs); k++) {
			if (strcmp(procs[k].kp_proc.p_comm, "SpringBoard") == 0) {
				unlink("/var/mobile/tmp/tweaks-starting");
				printf("mg_extra: respringing SpringBoard[%d] for PearlIDCapability\n", procs[k].kp_proc.p_pid);
				kill(procs[k].kp_proc.p_pid, SIGTERM);
			}
		}
	}
	free(procs);
}

static int
faceid_boot(int wait)
{
	int want = access(FACEID_ENGINE, X_OK) == 0;
	CFMutableDictionaryRef cache = load_cache(wait);

	if (cache == NULL) {
		return 2;
	}
	Boolean before = mg_bool(CFSTR("PearlIDCapability"));
	Boolean touch = mg_bool(CFSTR("TouchIDCapability"));
	CFMutableDictionaryRef extra = extra_of(cache);
	CFTypeRef have = CFDictionaryGetValue(extra, CFSTR(PEARL_KEY));
	int changed = 0;

	if (want && !before && have != kCFBooleanTrue) {
		CFDictionarySetValue(extra, CFSTR(PEARL_KEY), kCFBooleanTrue);
		changed = 1;
	} else if (!want && have != NULL) {
		CFDictionaryRemoveValue(extra, CFSTR(PEARL_KEY));
		changed = 1;
	}
	if (changed) {
		if (save_cache(cache) != 0) {
			CFRelease(cache);
			return 2;
		}
		printf("mg_extra: faceid: PearlIDCapability %s -> %s in MobileGestalt cache (TouchID=%s)\n",
		    before ? "true" : "false", want ? "true" : "unset", touch ? "true" : "false");
		if (want && !before && !boot_arg_is("faceid_respring", "0")) {
			sleep(2);
			respring();
		}
	} else {
		printf("mg_extra: faceid: PearlIDCapability already %s (TouchID=%s, cache untouched)\n",
		    before ? "true" : "false", touch ? "true" : "false");
	}
	CFRelease(cache);
	return 0;
}

int
main(int argc, char **argv)
{
	int wait = 0, i = 1;

	if (argc > 2 && strcmp(argv[1], "-w") == 0) {
		wait = atoi(argv[2]);
		i = 3;
	}
	if (argc - i >= 1 && strcmp(argv[i], "faceid-boot") == 0) {
		int console = open("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK);
		if (console >= 0) {
			dup2(console, 1);
			close(console);
		}
		setvbuf(stdout, NULL, _IOLBF, 0);
		return faceid_boot(wait ? wait : 300);
	}
	if (argc - i >= 1 && strcmp(argv[i], "show") == 0) {
		printf("mg_extra: PearlIDCapability=%s TouchIDCapability=%s\n",
		    mg_bool(CFSTR("PearlIDCapability")) ? "true" : "false",
		    mg_bool(CFSTR("TouchIDCapability")) ? "true" : "false");
		return 0;
	}
	fprintf(stderr, "usage: mg_extra [-w SECONDS] faceid-boot | show\n");
	return 2;
}
