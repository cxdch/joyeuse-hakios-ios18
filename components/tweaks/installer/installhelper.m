/*
 * installhelper: setuid-root helper for DarwinInstaller.app (and CLI ipa-install).
 *
 * Installs decrypted .ipa and .tipa archives directly on-device:
 *   1. Unpacks Payload/*.app via /var/jb/usr/bin/unzip
 *   2. Verifies arm64 slice presence and cryptid == 0 on every Mach-O
 *   3. Signs every Mach-O ad-hoc with /var/jb/usr/bin/ldid -Cadhoc preserving entitlements
 *      (our kernel's AMFI stand-in grants CS_PLATFORM_BINARY to ad-hoc signatures, so both
 *      standard decrypted .ipa apps and TrollStore .tipa utilities run natively)
 *   4. Places the bundle into /private/var/containers/Bundle/Application/<UUID>/ via
 *      MCMAppContainer (persisted across reboots by var_store)
 *   5. Registers the app and its PlugIns via LSApplicationWorkspace registerApplicationDictionary:
 *      (creating its data and group containers via MobileContainerManager)
 *
 * Usage:
 *   installhelper install <path.ipa|.tipa>
 *   installhelper uninstall <bundle-id>
 *   installhelper reregister <bundle-id>
 *   installhelper list
 *   installhelper restore
 *   installhelper uicache
 *   installhelper respring
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BUNDLE_CONTAINERS_DIR   @"/private/var/containers/Bundle/Application"
#define MARKER_FILENAME         @".darwin_installer.plist"
#define UNZIP_BIN               "/var/jb/usr/bin/unzip"
#define LDID_BIN                "/var/jb/usr/bin/ldid"
#define UICACHE_BIN             "/var/jb/usr/bin/uicache"
#define SBRELOAD_BIN            "/var/jb/usr/bin/sbreload"

#define MH_MAGIC_64             0xfeedfacfu
#define FAT_MAGIC               0xcafebabeu
#define FAT_MAGIC_64            0xcafebabfu
#define CPU_TYPE_ARM64          0x0100000c
#define CPU_SUBTYPE_ARM64E      2
#define LC_ENCRYPTION_INFO_64   0x2cu

@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
+ (instancetype)containerWithIdentifier:(NSString *)identifier error:(NSError **)error;
@property (nonatomic, readonly) NSURL *url;
- (void)destroyContainerWithCompletion:(void (^)(NSError *error))completion;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (nonatomic, readonly) NSURL *bundleURL;
@property (nonatomic, readonly) BOOL isInstalled;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
- (BOOL)unregisterApplication:(NSURL *)url;
- (BOOL)openApplicationWithBundleID:(NSString *)bundleID;
@end

static void
logf_line(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
	fputc('\n', stdout);
	fflush(stdout);
}

static int
run_tool(const char *path, char *const argv[], NSData **stdout_out)
{
	static char *const envp[] = {
		"PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin",
		"HOME=/var/root",
		NULL
	};
	posix_spawn_file_actions_t actions;
	int pipefd[2] = { -1, -1 };
	pid_t pid = 0;
	int status = 0;

	posix_spawn_file_actions_init(&actions);
	if (stdout_out != NULL) {
		if (pipe(pipefd) != 0) {
			posix_spawn_file_actions_destroy(&actions);
			return -1;
		}
		posix_spawn_file_actions_addclose(&actions, pipefd[0]);
		posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
		posix_spawn_file_actions_addclose(&actions, pipefd[1]);
	}
	int err = posix_spawn(&pid, path, &actions, NULL, argv, envp);
	posix_spawn_file_actions_destroy(&actions);
	if (err != 0) {
		if (pipefd[0] >= 0) {
			close(pipefd[0]);
			close(pipefd[1]);
		}
		logf_line("error: failed to spawn %s: %s", path, strerror(err));
		return -1;
	}
	if (stdout_out != NULL) {
		close(pipefd[1]);
		NSMutableData *buf = [NSMutableData data];
		uint8_t chunk[4096];
		ssize_t n;
		while ((n = read(pipefd[0], chunk, sizeof(chunk))) > 0) {
			[buf appendBytes:chunk length:(NSUInteger)n];
		}
		close(pipefd[0]);
		*stdout_out = buf;
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	if (WIFEXITED(status)) {
		return WEXITSTATUS(status);
	}
	return -1;
}

/* ---- Mach-O inspection (arm64 slice + encryption check) ---------------------------------------- */

enum macho_kind {
	MACHO_NONE = 0,
	MACHO_ARM64_OK,
	MACHO_ENCRYPTED,
	MACHO_ARM64E_ONLY,
	MACHO_NO_ARM64,
};

static void
inspect_thin(const uint8_t *buf, size_t len, size_t off, bool *has_arm64, bool *has_arm64e, bool *encrypted)
{
	if (off + 32 > len) {
		return;
	}
	uint32_t magic;
	memcpy(&magic, buf + off, 4);
	if (magic != MH_MAGIC_64) {
		return;
	}
	int32_t cputype, subtype;
	uint32_t ncmds;
	memcpy(&cputype, buf + off + 4, 4);
	memcpy(&subtype, buf + off + 8, 4);
	memcpy(&ncmds, buf + off + 16, 4);
	if (cputype != CPU_TYPE_ARM64) {
		return;
	}
	if ((subtype & 0xff) == CPU_SUBTYPE_ARM64E) {
		*has_arm64e = true;
	} else {
		*has_arm64 = true;
	}
	size_t p = off + 32;
	for (uint32_t i = 0; i < ncmds && p + 8 <= len; i++) {
		uint32_t cmd, cmdsize;
		memcpy(&cmd, buf + p, 4);
		memcpy(&cmdsize, buf + p + 4, 4);
		if (cmd == LC_ENCRYPTION_INFO_64 && p + 24 <= len) {
			uint32_t cryptid;
			memcpy(&cryptid, buf + p + 16, 4);
			if (cryptid != 0) {
				*encrypted = true;
			}
		}
		if (cmdsize < 8) {
			break;
		}
		p += cmdsize;
	}
}

static enum macho_kind
inspect_macho(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return MACHO_NONE;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 32) {
		close(fd);
		return MACHO_NONE;
	}
	size_t to_read = (size_t)(st.st_size < (1 << 20) ? st.st_size : (1 << 20));
	uint8_t *buf = malloc(to_read);
	if (!buf) {
		close(fd);
		return MACHO_NONE;
	}
	ssize_t got = read(fd, buf, to_read);
	close(fd);
	if (got < 32) {
		free(buf);
		return MACHO_NONE;
	}
	uint32_t le_magic, be_magic;
	memcpy(&le_magic, buf, 4);
	be_magic = OSSwapBigToHostInt32(le_magic);

	bool is_macho = false, has_arm64 = false, has_arm64e = false, encrypted = false;
	if (le_magic == MH_MAGIC_64) {
		is_macho = true;
		inspect_thin(buf, (size_t)got, 0, &has_arm64, &has_arm64e, &encrypted);
	} else if (be_magic == FAT_MAGIC || be_magic == FAT_MAGIC_64) {
		is_macho = true;
		bool fat64 = (be_magic == FAT_MAGIC_64);
		uint32_t nfat;
		memcpy(&nfat, buf + 4, 4);
		nfat = OSSwapBigToHostInt32(nfat);
		if (nfat > 16) {
			nfat = 16;
		}
		size_t esz = fat64 ? 32 : 20;
		for (uint32_t i = 0; i < nfat && 8 + (i + 1) * esz <= (size_t)got; i++) {
			uint64_t off = 0;
			if (fat64) {
				uint64_t raw;
				memcpy(&raw, buf + 8 + i * esz + 8, 8);
				off = OSSwapBigToHostInt64(raw);
			} else {
				uint32_t raw;
				memcpy(&raw, buf + 8 + i * esz + 8, 4);
				off = OSSwapBigToHostInt32(raw);
			}
			if (off < (size_t)got) {
				inspect_thin(buf, (size_t)got, (size_t)off, &has_arm64, &has_arm64e, &encrypted);
			}
		}
	}
	free(buf);
	if (!is_macho) {
		return MACHO_NONE;
	}
	if (encrypted) {
		return MACHO_ENCRYPTED;
	}
	if (has_arm64) {
		return MACHO_ARM64_OK;
	}
	if (has_arm64e) {
		return MACHO_ARM64E_ONLY;
	}
	return MACHO_NO_ARM64;
}

static NSDictionary *
dump_entitlements(NSString *binaryPath)
{
	if (!binaryPath || ![[NSFileManager defaultManager] fileExistsAtPath:binaryPath]) {
		return nil;
	}
	NSData *out = nil;
	char *argv[] = { LDID_BIN, "-e", (char *)binaryPath.fileSystemRepresentation, NULL };
	if (run_tool(LDID_BIN, argv, &out) != 0 || out.length == 0) {
		return nil;
	}
	id plist = [NSPropertyListSerialization propertyListWithData:out options:NSPropertyListImmutable format:NULL error:nil];
	return [plist isKindOfClass:[NSDictionary class]] ? (NSDictionary *)plist : nil;
}

static BOOL
sign_macho_adhoc(NSString *binaryPath)
{
	NSData *entData = nil;
	char *dump_argv[] = { LDID_BIN, "-e", (char *)binaryPath.fileSystemRepresentation, NULL };
	(void)run_tool(LDID_BIN, dump_argv, &entData);

	NSDictionary *ents = nil;
	if (entData.length > 0) {
		id plist = [NSPropertyListSerialization propertyListWithData:entData options:NSPropertyListImmutable format:NULL error:nil];
		if ([plist isKindOfClass:[NSDictionary class]]) {
			ents = (NSDictionary *)plist;
		}
	}

	NSString *entPath = nil;
	int rc;
	if (ents && ents.count > 0) {
		entPath = [NSString stringWithFormat:@"/var/tmp/darwin-ent-%d-%u.plist", (int)getpid(), arc4random()];
		NSData *xml = [NSPropertyListSerialization dataWithPropertyList:ents format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
		[xml writeToFile:entPath atomically:YES];
		NSString *sflag = [@"-S" stringByAppendingString:entPath];
		char *sign_argv[] = { LDID_BIN, "-Cadhoc", (char *)sflag.UTF8String, (char *)binaryPath.fileSystemRepresentation, NULL };
		rc = run_tool(LDID_BIN, sign_argv, NULL);
		unlink(entPath.fileSystemRepresentation);
	} else {
		char *sign_argv[] = { LDID_BIN, "-Cadhoc", "-S", (char *)binaryPath.fileSystemRepresentation, NULL };
		rc = run_tool(LDID_BIN, sign_argv, NULL);
	}
	return rc == 0;
}

/* ---- MobileContainerManager & LaunchServices registration -------------------------------------- */

static void
load_private_frameworks(void)
{
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
}

static NSDictionary *
group_containers_for_entitlements(NSDictionary *ents, BOOL systemGroups)
{
	if (!ents) {
		return nil;
	}
	NSString *key = systemGroups ? @"com.apple.security.system-groups" : @"com.apple.security.application-groups";
	Class mcmClass = NSClassFromString(systemGroups ? @"MCMSystemDataContainer" : @"MCMSharedDataContainer");
	NSArray *ids = ents[key];
	if (!mcmClass || ![ids isKindOfClass:[NSArray class]] || ids.count == 0) {
		return nil;
	}
	NSMutableDictionary *out = [NSMutableDictionary dictionary];
	for (id item in ids) {
		if (![item isKindOfClass:[NSString class]]) {
			continue;
		}
		MCMContainer *c = [mcmClass containerWithIdentifier:item createIfNecessary:YES existed:NULL error:nil];
		if (c.url.path) {
			out[item] = c.url.path;
		}
	}
	return out.count > 0 ? out : nil;
}

static BOOL
containerization_for_entitlements(NSDictionary *ents, NSString **customContainerOut)
{
	id noContainer = ents[@"com.apple.private.security.no-container"];
	if ([noContainer isKindOfClass:[NSNumber class]] && [noContainer boolValue]) {
		return NO;
	}
	id containerReq = ents[@"com.apple.private.security.container-required"];
	if ([containerReq isKindOfClass:[NSNumber class]] && ![containerReq boolValue]) {
		return NO;
	}
	if ([containerReq isKindOfClass:[NSString class]]) {
		*customContainerOut = (NSString *)containerReq;
	}
	return YES;
}

static NSDictionary *
env_for_container(NSString *containerPath, BOOL isContainerized)
{
	NSString *homeDir = isContainerized && containerPath ? containerPath : @"/var/mobile";
	NSString *tmpDir = isContainerized && containerPath ? [containerPath stringByAppendingPathComponent:@"tmp"] : @"/var/tmp";
	return @{
		@"CFFIXED_USER_HOME": homeDir,
		@"HOME": homeDir,
		@"TMPDIR": tmpDir,
	};
}

static BOOL
register_app_bundle(NSString *appPath)
{
	load_private_frameworks();
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *stdPath = appPath.stringByResolvingSymlinksInPath.stringByStandardizingPath;
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[stdPath stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bundleID = info[@"CFBundleIdentifier"];
	NSString *execName = info[@"CFBundleExecutable"];
	if (![bundleID isKindOfClass:[NSString class]] || ![execName isKindOfClass:[NSString class]]) {
		logf_line("error: invalid Info.plist in %s", stdPath.UTF8String);
		return NO;
	}

	NSString *execPath = [stdPath stringByAppendingPathComponent:execName];
	NSDictionary *ents = dump_entitlements(execPath);
	NSString *dataID = bundleID;
	BOOL containerized = containerization_for_entitlements(ents, &dataID);

	Class dataClass = NSClassFromString(@"MCMAppDataContainer");
	MCMContainer *dataContainer = dataClass ? [dataClass containerWithIdentifier:dataID createIfNecessary:YES existed:NULL error:nil] : nil;
	NSString *containerPath = dataContainer.url.path;

	BOOL isUserApp = [stdPath hasPrefix:@"/var/containers"] || [stdPath hasPrefix:@"/private/var/containers"];
	NSMutableDictionary *dict = [NSMutableDictionary dictionary];
	if (ents) {
		dict[@"Entitlements"] = ents;
	}
	dict[@"ApplicationType"] = isUserApp ? @"User" : @"System";
	dict[@"CFBundleIdentifier"] = bundleID;
	dict[@"CodeInfoIdentifier"] = bundleID;
	dict[@"CompatibilityState"] = @0;
	dict[@"IsContainerized"] = @(containerized);
	if (containerPath) {
		dict[@"Container"] = containerPath;
		dict[@"EnvironmentVariables"] = env_for_container(containerPath, containerized);
	}
	dict[@"IsDeletable"] = @(isUserApp);
	dict[@"Path"] = stdPath;
	dict[@"SignerOrganization"] = @"Apple Inc.";
	dict[@"SignatureVersion"] = @132352;
	dict[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
	dict[@"IsAdHocSigned"] = @YES;
	dict[@"LSInstallType"] = @1;
	dict[@"HasMIDBasedSINF"] = @0;
	dict[@"MissingSINF"] = @0;
	dict[@"FamilyID"] = @0;
	dict[@"IsOnDemandInstallCapable"] = @0;

	id teamID = ents[@"com.apple.developer.team-identifier"];
	if ([teamID isKindOfClass:[NSString class]]) {
		dict[@"TeamIdentifier"] = teamID;
	}

	NSDictionary *appGroups = group_containers_for_entitlements(ents, NO);
	NSDictionary *sysGroups = group_containers_for_entitlements(ents, YES);
	NSMutableDictionary *allGroups = [NSMutableDictionary dictionary];
	if (appGroups) {
		[allGroups addEntriesFromDictionary:appGroups];
		dict[@"HasAppGroupContainers"] = @YES;
	}
	if (sysGroups) {
		[allGroups addEntriesFromDictionary:sysGroups];
		dict[@"HasSystemGroupContainers"] = @YES;
	}
	if (allGroups.count > 0) {
		dict[@"GroupContainers"] = allGroups;
	}

	/* Register embedded PlugIns (.appex) if present */
	NSString *pluginsDir = [stdPath stringByAppendingPathComponent:@"PlugIns"];
	NSArray *pluginNames = [fm contentsOfDirectoryAtPath:pluginsDir error:nil];
	NSMutableDictionary *bundlePlugins = [NSMutableDictionary dictionary];
	Class pluginDataClass = NSClassFromString(@"MCMPluginKitPluginDataContainer");
	for (NSString *pname in pluginNames) {
		if (![pname hasSuffix:@".appex"]) {
			continue;
		}
		NSString *ppath = [pluginsDir stringByAppendingPathComponent:pname];
		NSDictionary *pinfo = [NSDictionary dictionaryWithContentsOfFile:[ppath stringByAppendingPathComponent:@"Info.plist"]];
		NSString *pbid = pinfo[@"CFBundleIdentifier"];
		NSString *pexec = pinfo[@"CFBundleExecutable"];
		if (![pbid isKindOfClass:[NSString class]] || ![pexec isKindOfClass:[NSString class]]) {
			continue;
		}
		NSDictionary *pents = dump_entitlements([ppath stringByAppendingPathComponent:pexec]);
		NSString *pdataID = pbid;
		BOOL pcont = containerization_for_entitlements(pents, &pdataID);
		MCMContainer *pc = pluginDataClass ? [pluginDataClass containerWithIdentifier:pdataID createIfNecessary:YES existed:NULL error:nil] : nil;
		NSString *pcPath = pc.url.path;

		NSMutableDictionary *pdict = [NSMutableDictionary dictionary];
		if (pents) {
			pdict[@"Entitlements"] = pents;
		}
		pdict[@"ApplicationType"] = @"PluginKitPlugin";
		pdict[@"CFBundleIdentifier"] = pbid;
		pdict[@"CodeInfoIdentifier"] = pbid;
		pdict[@"CompatibilityState"] = @0;
		pdict[@"IsContainerized"] = @(pcont);
		if (pcPath) {
			pdict[@"Container"] = pcPath;
			pdict[@"EnvironmentVariables"] = env_for_container(pcPath, pcont);
		}
		pdict[@"Path"] = ppath;
		pdict[@"PluginOwnerBundleID"] = bundleID;
		pdict[@"SignerOrganization"] = @"Apple Inc.";
		pdict[@"SignatureVersion"] = @132352;
		pdict[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
		id pteam = pents[@"com.apple.developer.team-identifier"];
		if ([pteam isKindOfClass:[NSString class]]) {
			pdict[@"TeamIdentifier"] = pteam;
		}
		NSDictionary *pg = group_containers_for_entitlements(pents, NO);
		NSDictionary *psg = group_containers_for_entitlements(pents, YES);
		NSMutableDictionary *pall = [NSMutableDictionary dictionary];
		if (pg) {
			[pall addEntriesFromDictionary:pg];
			pdict[@"HasAppGroupContainers"] = @YES;
		}
		if (psg) {
			[pall addEntriesFromDictionary:psg];
			pdict[@"HasSystemGroupContainers"] = @YES;
		}
		if (pall.count > 0) {
			pdict[@"GroupContainers"] = pall;
		}
		bundlePlugins[pbid] = pdict;
	}
	dict[@"_LSBundlePlugins"] = bundlePlugins;

	Class wsClass = NSClassFromString(@"LSApplicationWorkspace");
	LSApplicationWorkspace *ws = [wsClass defaultWorkspace];
	if (ws && [ws registerApplicationDictionary:dict]) {
		return YES;
	}
	logf_line("warning: registerApplicationDictionary failed for %s, trying uicache -p", stdPath.UTF8String);
	char *uargv[] = { UICACHE_BIN, "-p", (char *)stdPath.fileSystemRepresentation, NULL };
	return run_tool(UICACHE_BIN, uargv, NULL) == 0;
}

static BOOL
unregister_app_bundle(NSString *appPath)
{
	load_private_frameworks();
	Class wsClass = NSClassFromString(@"LSApplicationWorkspace");
	LSApplicationWorkspace *ws = [wsClass defaultWorkspace];
	if (!ws || !appPath) {
		return NO;
	}
	return [ws unregisterApplication:[NSURL fileURLWithPath:appPath]];
}

static void
fix_bundle_permissions(NSString *rootPath)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSDirectoryEnumerator *en = [fm enumeratorAtPath:rootPath];
	NSString *rel;

	chmod(rootPath.fileSystemRepresentation, 0755);
	chown(rootPath.fileSystemRepresentation, 33, 33);
	while ((rel = [en nextObject]) != nil) {
		NSString *full = [rootPath stringByAppendingPathComponent:rel];
		struct stat st;
		if (lstat(full.fileSystemRepresentation, &st) != 0) {
			continue;
		}
		lchown(full.fileSystemRepresentation, 33, 33);
		if (S_ISDIR(st.st_mode)) {
			chmod(full.fileSystemRepresentation, 0755);
		} else if (S_ISREG(st.st_mode)) {
			BOOL exec = (st.st_mode & 0111) != 0 || inspect_macho(full.fileSystemRepresentation) != MACHO_NONE;
			chmod(full.fileSystemRepresentation, exec ? 0755 : 0644);
		}
	}
}

/* ---- Subcommands ------------------------------------------------------------------------------- */

static int
cmd_install(const char *archive_cstr)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *archive = [NSString stringWithUTF8String:archive_cstr];
	if (![fm fileExistsAtPath:archive]) {
		logf_line("error: file not found: %s", archive_cstr);
		return 1;
	}

	char tmpl[] = "/var/tmp/darwin-ipa-XXXXXX";
	if (!mkdtemp(tmpl)) {
		logf_line("error: mkdtemp failed: %s", strerror(errno));
		return 1;
	}
	NSString *staging = [NSString stringWithUTF8String:tmpl];
	int rc = 1;

	@try {
		logf_line("Extracting %s...", archive.lastPathComponent.UTF8String);
		char *uargv[] = { UNZIP_BIN, "-q", "-o", (char *)archive.fileSystemRepresentation, "-d", (char *)staging.fileSystemRepresentation, NULL };
		if (run_tool(UNZIP_BIN, uargv, NULL) != 0) {
			logf_line("error: unzip failed (corrupt or unsupported archive)");
			goto cleanup;
		}

		NSString *payload = [staging stringByAppendingPathComponent:@"Payload"];
		NSArray *items = [fm contentsOfDirectoryAtPath:payload error:nil];
		NSString *appName = nil;
		for (NSString *it in items) {
			if ([it hasSuffix:@".app"]) {
				appName = it;
				break;
			}
		}
		if (!appName) {
			logf_line("error: archive has no Payload/*.app bundle");
			goto cleanup;
		}
		NSString *stagedApp = [payload stringByAppendingPathComponent:appName];
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[stagedApp stringByAppendingPathComponent:@"Info.plist"]];
		NSString *bundleID = info[@"CFBundleIdentifier"];
		NSString *execName = info[@"CFBundleExecutable"];
		NSString *displayName = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: [appName stringByDeletingPathExtension];
		NSString *version = info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"] ?: @"1.0";
		if (![bundleID isKindOfClass:[NSString class]] || bundleID.length == 0 ||
		    ![execName isKindOfClass:[NSString class]] || execName.length == 0) {
			logf_line("error: Info.plist is missing CFBundleIdentifier or CFBundleExecutable");
			goto cleanup;
		}
		if ([bundleID hasPrefix:@"com.apple."] || [bundleID isEqualToString:@"org.darwin.IPAInstaller"] ||
		    [bundleID isEqualToString:@"org.coolstar.SileoStore"]) {
			logf_line("error: refusing to overwrite protected system bundle %s", bundleID.UTF8String);
			goto cleanup;
		}
		logf_line("Found %s (%s, v%s)", displayName.UTF8String, bundleID.UTF8String, version.UTF8String);

		/* Remove stale _CodeSignature directories and validate + sign every Mach-O */
		NSString *mainExec = [stagedApp stringByAppendingPathComponent:execName];
		enum macho_kind mainKind = inspect_macho(mainExec.fileSystemRepresentation);
		if (mainKind == MACHO_ENCRYPTED) {
			logf_line("error: %s is FairPlay-encrypted (cryptid != 0). Use a decrypted .ipa/.tipa.", execName.UTF8String);
			goto cleanup;
		}
		if (mainKind == MACHO_ARM64E_ONLY) {
			logf_line("error: %s is arm64e-only (this device runs plain arm64 userland).", execName.UTF8String);
			goto cleanup;
		}
		if (mainKind != MACHO_ARM64_OK) {
			logf_line("error: %s has no arm64 Mach-O slice.", execName.UTF8String);
			goto cleanup;
		}

		NSMutableArray<NSString *> *machos = [NSMutableArray array];
		NSMutableArray<NSString *> *sigDirs = [NSMutableArray array];
		NSDirectoryEnumerator *en = [fm enumeratorAtPath:stagedApp];
		NSString *rel;
		while ((rel = [en nextObject]) != nil) {
			NSString *full = [stagedApp stringByAppendingPathComponent:rel];
			struct stat st;
			if (lstat(full.fileSystemRepresentation, &st) != 0 || S_ISLNK(st.st_mode)) {
				continue;
			}
			if (S_ISDIR(st.st_mode) && [full.lastPathComponent isEqualToString:@"_CodeSignature"]) {
				[sigDirs addObject:full];
				continue;
			}
			if (!S_ISREG(st.st_mode)) {
				continue;
			}
			enum macho_kind kind = inspect_macho(full.fileSystemRepresentation);
			if (kind == MACHO_ENCRYPTED) {
				logf_line("error: %s is FairPlay-encrypted (cryptid != 0).", rel.UTF8String);
				goto cleanup;
			}
			if (kind == MACHO_ARM64E_ONLY) {
				logf_line("error: %s is arm64e-only (no arm64 slice).", rel.UTF8String);
				goto cleanup;
			}
			if (kind == MACHO_ARM64_OK) {
				[machos addObject:full];
			}
		}
		for (NSString *sd in sigDirs) {
			[fm removeItemAtPath:sd error:nil];
		}

		logf_line("Signing %lu Mach-O binary(ies) ad-hoc...", (unsigned long)machos.count);
		for (NSString *m in machos) {
			if (!sign_macho_adhoc(m)) {
				logf_line("error: ldid failed on %s", m.lastPathComponent.UTF8String);
				goto cleanup;
			}
		}

		/* Allocate or reuse bundle container in /private/var/containers/Bundle/Application/<UUID> */
		load_private_frameworks();
		NSString *containerDir = nil;
		Class appContClass = NSClassFromString(@"MCMAppContainer");
		if (appContClass) {
			NSError *mcmErr = nil;
			BOOL existed = NO;
			MCMContainer *cont = [appContClass containerWithIdentifier:bundleID createIfNecessary:YES existed:&existed error:&mcmErr];
			if (cont.url.path) {
				containerDir = cont.url.path;
			} else if (mcmErr) {
				logf_line("note: MCMAppContainer fallback (%s)", mcmErr.localizedDescription.UTF8String);
			}
		}
		if (!containerDir) {
			/* Check if an existing container for this bundleID already exists */
			for (NSString *uuid in [fm contentsOfDirectoryAtPath:BUNDLE_CONTAINERS_DIR error:nil]) {
				NSString *cand = [BUNDLE_CONTAINERS_DIR stringByAppendingPathComponent:uuid];
				NSDictionary *m = [NSDictionary dictionaryWithContentsOfFile:[cand stringByAppendingPathComponent:MARKER_FILENAME]];
				if ([m[@"BundleIdentifier"] isEqualToString:bundleID]) {
					containerDir = cand;
					break;
				}
			}
		}
		if (!containerDir) {
			NSString *uuid = [NSUUID UUID].UUIDString;
			containerDir = [BUNDLE_CONTAINERS_DIR stringByAppendingPathComponent:uuid];
			[fm createDirectoryAtPath:containerDir withIntermediateDirectories:YES attributes:nil error:nil];
			NSDictionary *meta = @{
				@"MCMMetadataIdentifier": bundleID,
				@"MCMMetadataUUID": uuid,
				@"MCMMetadataContentClass": @1,
				@"MCMMetadataVersion": @2,
				@"MCMMetadataPersona": @"Personal",
			};
			NSData *metaData = [NSPropertyListSerialization dataWithPropertyList:meta format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
			[metaData writeToFile:[containerDir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"] atomically:YES];
		}

		/* Replace any previous .app inside this bundle container */
		for (NSString *entry in [fm contentsOfDirectoryAtPath:containerDir error:nil]) {
			if ([entry hasSuffix:@".app"]) {
				[fm removeItemAtPath:[containerDir stringByAppendingPathComponent:entry] error:nil];
			}
		}

		NSString *destApp = [containerDir stringByAppendingPathComponent:appName];
		NSError *moveErr = nil;
		if (![fm moveItemAtPath:stagedApp toPath:destApp error:&moveErr]) {
			if (![fm copyItemAtPath:stagedApp toPath:destApp error:&moveErr]) {
				logf_line("error: placing bundle failed: %s", moveErr.localizedDescription.UTF8String);
				goto cleanup;
			}
		}
		chmod(containerDir.fileSystemRepresentation, 0755);
		chown(containerDir.fileSystemRepresentation, 33, 33);
		fix_bundle_permissions(destApp);

		NSDictionary *marker = @{
			@"BundleIdentifier": bundleID,
			@"DisplayName": displayName,
			@"Version": version,
			@"AppName": appName,
			@"AppPath": destApp,
			@"InstalledAt": @((long long)[[NSDate date] timeIntervalSince1970]),
		};
		[marker writeToFile:[containerDir stringByAppendingPathComponent:MARKER_FILENAME] atomically:YES];

		logf_line("Registering %s with LaunchServices...", bundleID.UTF8String);
		if (!register_app_bundle(destApp)) {
			logf_line("error: LaunchServices registration failed");
			goto cleanup;
		}
		logf_line("INSTALLED %s %s", bundleID.UTF8String, displayName.UTF8String);
		rc = 0;
	}
	@catch (NSException *ex) {
		logf_line("error: exception %s: %s", ex.name.UTF8String, ex.reason.UTF8String);
	}

cleanup:
	[fm removeItemAtPath:staging error:nil];
	return rc;
}

static NSString *
find_container_for_bundle(NSString *bundleID, NSString **appPathOut)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *uuid in [fm contentsOfDirectoryAtPath:BUNDLE_CONTAINERS_DIR error:nil]) {
		NSString *cdir = [BUNDLE_CONTAINERS_DIR stringByAppendingPathComponent:uuid];
		NSDictionary *m = [NSDictionary dictionaryWithContentsOfFile:[cdir stringByAppendingPathComponent:MARKER_FILENAME]];
		if ([m[@"BundleIdentifier"] isEqualToString:bundleID]) {
			if (appPathOut) {
				*appPathOut = m[@"AppPath"];
			}
			return cdir;
		}
	}
	return nil;
}

static int
cmd_uninstall(const char *bundle_cstr)
{
	load_private_frameworks();
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *bundleID = [NSString stringWithUTF8String:bundle_cstr];
	NSString *appPath = nil;
	NSString *containerDir = find_container_for_bundle(bundleID, &appPath);

	if (!appPath) {
		Class proxyClass = NSClassFromString(@"LSApplicationProxy");
		LSApplicationProxy *proxy = proxyClass ? [proxyClass applicationProxyForIdentifier:bundleID] : nil;
		appPath = proxy.bundleURL.path;
	}
	if (appPath) {
		logf_line("Unregistering %s...", bundleID.UTF8String);
		(void)unregister_app_bundle(appPath);
	}
	if (containerDir) {
		[fm removeItemAtPath:containerDir error:nil];
	}

	/* Clean up MCM containers if present */
	Class appContClass = NSClassFromString(@"MCMAppContainer");
	Class dataContClass = NSClassFromString(@"MCMAppDataContainer");
	for (Class cls in @[ appContClass ?: [NSNull class], dataContClass ?: [NSNull class] ]) {
		if ((id)cls == [NSNull class]) {
			continue;
		}
		MCMContainer *c = [cls containerWithIdentifier:bundleID error:nil];
		if (c && [c respondsToSelector:@selector(destroyContainerWithCompletion:)]) {
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);
			[c destroyContainerWithCompletion:^(__unused NSError *err) {
				dispatch_semaphore_signal(sem);
			}];
			dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
		}
	}
	logf_line("UNINSTALLED %s", bundleID.UTF8String);
	return 0;
}

static int
cmd_reregister(const char *bundle_cstr)
{
	NSString *bundleID = [NSString stringWithUTF8String:bundle_cstr];
	NSString *appPath = nil;
	(void)find_container_for_bundle(bundleID, &appPath);
	if (!appPath || ![[NSFileManager defaultManager] fileExistsAtPath:appPath]) {
		logf_line("error: %s is not installed by IPA Installer", bundle_cstr);
		return 1;
	}
	if (!register_app_bundle(appPath)) {
		return 1;
	}
	logf_line("REGISTERED %s", bundle_cstr);
	return 0;
}

static int
cmd_list(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray *list = [NSMutableArray array];

	for (NSString *uuid in [fm contentsOfDirectoryAtPath:BUNDLE_CONTAINERS_DIR error:nil]) {
		NSString *cdir = [BUNDLE_CONTAINERS_DIR stringByAppendingPathComponent:uuid];
		NSDictionary *m = [NSDictionary dictionaryWithContentsOfFile:[cdir stringByAppendingPathComponent:MARKER_FILENAME]];
		if (![m isKindOfClass:[NSDictionary class]]) {
			continue;
		}
		NSString *appPath = m[@"AppPath"];
		if (!appPath || ![fm fileExistsAtPath:appPath]) {
			continue;
		}
		[list addObject:@{
			@"bundleID": m[@"BundleIdentifier"] ?: @"",
			@"name": m[@"DisplayName"] ?: @"",
			@"version": m[@"Version"] ?: @"",
			@"path": appPath,
		}];
	}
	[list sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
		return [a[@"name"] localizedCaseInsensitiveCompare:b[@"name"]];
	}];
	NSData *json = [NSJSONSerialization dataWithJSONObject:list options:0 error:nil];
	if (json) {
		fwrite(json.bytes, 1, json.length, stdout);
		fputc('\n', stdout);
	}
	return 0;
}

static int
cmd_restore(BOOL force)
{
	load_private_frameworks();
	NSFileManager *fm = [NSFileManager defaultManager];
	Class proxyClass = NSClassFromString(@"LSApplicationProxy");
	int restored = 0;

	for (NSString *uuid in [fm contentsOfDirectoryAtPath:BUNDLE_CONTAINERS_DIR error:nil]) {
		NSString *cdir = [BUNDLE_CONTAINERS_DIR stringByAppendingPathComponent:uuid];
		NSDictionary *m = [NSDictionary dictionaryWithContentsOfFile:[cdir stringByAppendingPathComponent:MARKER_FILENAME]];
		if (![m isKindOfClass:[NSDictionary class]]) {
			continue;
		}
		NSString *bundleID = m[@"BundleIdentifier"];
		NSString *appPath = m[@"AppPath"];
		if (!bundleID || !appPath || ![fm fileExistsAtPath:appPath]) {
			continue;
		}
		if (!force && proxyClass) {
			LSApplicationProxy *p = [proxyClass applicationProxyForIdentifier:bundleID];
			if (p && p.isInstalled && p.bundleURL) {
				continue;
			}
		}
		if (register_app_bundle(appPath)) {
			logf_line("Restored %s", bundleID.UTF8String);
			restored++;
		}
	}
	if (force) {
		logf_line("Re-registered %d user app(s).", restored);
	}
	return 0;
}

static int
cmd_uicache(void)
{
	logf_line("Refreshing installed user apps...");
	cmd_restore(YES);
	if (access(UICACHE_BIN, X_OK) == 0) {
		logf_line("Running uicache -a...");
		char *argv[] = { UICACHE_BIN, "-a", NULL };
		(void)run_tool(UICACHE_BIN, argv, NULL);
	}
	logf_line("Icon cache refreshed.");
	return 0;
}

static int
cmd_respring(void)
{
	logf_line("Restarting SpringBoard...");
	if (access(SBRELOAD_BIN, X_OK) == 0) {
		char *argv[] = { SBRELOAD_BIN, NULL };
		if (run_tool(SBRELOAD_BIN, argv, NULL) == 0) {
			return 0;
		}
	}
	char *argv[] = { "/var/jb/usr/bin/killall", "-9", "SpringBoard", NULL };
	return run_tool("/var/jb/usr/bin/killall", argv, NULL) == 0 ? 0 : 1;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		/* Elevate to root when invoked via setuid-root from DarwinInstaller.app */
		(void)setgid(0);
		(void)setuid(0);

		if (argc < 2) {
			fprintf(stderr, "usage: installhelper <install FILE | uninstall BID | reregister BID | list | restore | uicache | respring>\n");
			return 2;
		}
		const char *cmd = argv[1];
		if (strcmp(cmd, "install") == 0 && argc >= 3) {
			return cmd_install(argv[2]);
		}
		if (strcmp(cmd, "uninstall") == 0 && argc >= 3) {
			return cmd_uninstall(argv[2]);
		}
		if (strcmp(cmd, "reregister") == 0 && argc >= 3) {
			return cmd_reregister(argv[2]);
		}
		if (strcmp(cmd, "list") == 0) {
			return cmd_list();
		}
		if (strcmp(cmd, "restore") == 0) {
			return cmd_restore(NO);
		}
		if (strcmp(cmd, "uicache") == 0) {
			return cmd_uicache();
		}
		if (strcmp(cmd, "respring") == 0) {
			return cmd_respring();
		}
		fprintf(stderr, "unknown command: %s\n", cmd);
		return 2;
	}
}
