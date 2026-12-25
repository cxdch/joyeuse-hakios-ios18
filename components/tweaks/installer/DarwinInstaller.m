/*
 * DarwinInstaller.app: native on-device .ipa / .tipa installer and app manager for HackiOS.
 *
 * Supports:
 *   - Picking .ipa / .tipa files directly via UIDocumentPickerViewController (Files / Safari Downloads)
 *   - "Open In" / Share sheet directly from Files or Safari (CFBundleDocumentTypes)
 *   - Listing, launching, re-registering, and uninstalling user-installed apps
 *   - Quick shortcuts to Sileo, Refresh Icon Cache (uicache), and Respring
 */
#import <UIKit/UIKit.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)openApplicationWithBundleID:(NSString *)bundleID;
@end

static NSString *
helper_path(void)
{
	return [[NSBundle mainBundle].bundlePath stringByAppendingPathComponent:@"installhelper"];
}

static UIImage *
icon_for_app_path(NSString *appPath)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[appPath stringByAppendingPathComponent:@"Info.plist"]];
	NSMutableArray<NSString *> *candidates = [NSMutableArray array];

	NSDictionary *icons = info[@"CFBundleIcons"];
	NSArray *primary = icons[@"CFBundlePrimaryIcon"][@"CFBundleIconFiles"];
	if ([primary isKindOfClass:[NSArray class]]) {
		[candidates addObjectsFromArray:primary];
	}
	NSArray *legacy = info[@"CFBundleIconFiles"];
	if ([legacy isKindOfClass:[NSArray class]]) {
		[candidates addObjectsFromArray:legacy];
	}
	[candidates addObjectsFromArray:@[ @"AppIcon60x60@3x", @"AppIcon60x60@2x", @"AppIcon76x76@2x~ipad", @"Icon-60@2x", @"Icon" ]];

	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *base in candidates) {
		for (NSString *suffix in @[ @"@3x.png", @"@2x.png", @".png", @"" ]) {
			NSString *p = [appPath stringByAppendingPathComponent:[base stringByAppendingString:suffix]];
			if ([fm fileExistsAtPath:p]) {
				UIImage *img = [UIImage imageWithContentsOfFile:p];
				if (img) {
					return img;
				}
			}
		}
	}
	return [UIImage systemImageNamed:@"app.fill"];
}

static int
spawn_helper(NSArray<NSString *> *args, void (^onLine)(NSString *line), NSMutableString *allOut)
{
	NSString *path = helper_path();
	NSUInteger argc = args.count + 1;
	char **argv = calloc(argc + 1, sizeof(char *));
	argv[0] = strdup(path.fileSystemRepresentation);
	for (NSUInteger i = 0; i < args.count; i++) {
		argv[i + 1] = strdup(args[i].UTF8String);
	}

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		for (NSUInteger i = 0; i < argc; i++) {
			free(argv[i]);
		}
		free(argv);
		return -1;
	}

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addclose(&actions, pipefd[0]);
	posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&actions, pipefd[1]);

	pid_t pid = 0;
	char *envp[] = { "PATH=/var/jb/usr/bin:/var/jb/bin:/usr/bin:/bin", "HOME=/var/mobile", NULL };
	int err = posix_spawn(&pid, path.fileSystemRepresentation, &actions, NULL, argv, envp);
	posix_spawn_file_actions_destroy(&actions);
	close(pipefd[1]);

	for (NSUInteger i = 0; i < argc; i++) {
		free(argv[i]);
	}
	free(argv);

	if (err != 0) {
		close(pipefd[0]);
		NSString *msg = [NSString stringWithFormat:@"Failed to run helper: %s\n", strerror(err)];
		if (allOut) {
			[allOut appendString:msg];
		}
		if (onLine) {
			onLine(msg);
		}
		return -1;
	}

	FILE *fp = fdopen(pipefd[0], "r");
	if (fp) {
		char buf[1024];
		while (fgets(buf, sizeof(buf), fp) != NULL) {
			NSString *line = [NSString stringWithUTF8String:buf] ?: @"";
			if (allOut) {
				[allOut appendString:line];
			}
			if (onLine) {
				onLine(line);
			}
		}
		fclose(fp);
	} else {
		close(pipefd[0]);
	}

	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* ---- Live install/action log sheet ------------------------------------------------------------- */

@interface LogSheetController : UIViewController
@property (nonatomic, strong) UITextView *logView;
@property (nonatomic, strong) UIActivityIndicatorView *spinner;
@property (nonatomic, strong) UIBarButtonItem *closeButton;
@property (nonatomic, strong) UIBarButtonItem *openButton;
@property (nonatomic, copy) NSString *installedBundleID;
- (void)appendText:(NSString *)text;
- (void)finishWithSuccess:(BOOL)ok bundleID:(NSString *)bundleID;
@end

@implementation LogSheetController

- (void)viewDidLoad {
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor systemBackgroundColor];
	self.spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	[self.spinner startAnimating];
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithCustomView:self.spinner];
	self.closeButton = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(dismissSelf)];
	self.closeButton.enabled = NO;
	self.navigationItem.rightBarButtonItem = self.closeButton;

	self.logView = [[UITextView alloc] initWithFrame:CGRectZero];
	self.logView.translatesAutoresizingMaskIntoConstraints = NO;
	self.logView.editable = NO;
	self.logView.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular];
	self.logView.backgroundColor = [UIColor secondarySystemBackgroundColor];
	self.logView.layer.cornerRadius = 12;
	self.logView.textContainerInset = UIEdgeInsetsMake(12, 12, 12, 12);
	[self.view addSubview:self.logView];

	UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[self.logView.topAnchor constraintEqualToAnchor:safe.topAnchor constant:12],
		[self.logView.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
		[self.logView.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
		[self.logView.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-16],
	]];
}

- (void)appendText:(NSString *)text {
	dispatch_async(dispatch_get_main_queue(), ^{
		self.logView.text = [self.logView.text stringByAppendingString:text];
		NSRange end = NSMakeRange(self.logView.text.length, 0);
		[self.logView scrollRangeToVisible:end];
	});
}

- (void)finishWithSuccess:(BOOL)ok bundleID:(NSString *)bundleID {
	dispatch_async(dispatch_get_main_queue(), ^{
		[self.spinner stopAnimating];
		self.navigationItem.leftBarButtonItem = nil;
		self.closeButton.enabled = YES;
		if (ok && bundleID.length > 0) {
			self.installedBundleID = bundleID;
			self.openButton = [[UIBarButtonItem alloc] initWithTitle:@"Open App" style:UIBarButtonItemStyleDone target:self action:@selector(openInstalledApp)];
			self.navigationItem.leftBarButtonItem = self.openButton;
		}
	});
}

- (void)openInstalledApp {
	NSString *bid = self.installedBundleID;
	[self dismissViewControllerAnimated:YES completion:^{
		Class ws = NSClassFromString(@"LSApplicationWorkspace");
		[[ws defaultWorkspace] openApplicationWithBundleID:bid];
	}];
}

- (void)dismissSelf {
	[self dismissViewControllerAnimated:YES completion:nil];
}

@end

/* ---- Main table view controller ---------------------------------------------------------------- */

@interface InstallerViewController : UITableViewController <UIDocumentPickerDelegate>
@property (nonatomic, strong) NSArray<NSDictionary *> *installedApps;
- (void)promptAndInstallURL:(NSURL *)url;
@end

@implementation InstallerViewController

- (instancetype)init {
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"IPA Installer";
	self.navigationController.navigationBar.prefersLargeTitles = YES;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:self action:@selector(pickPackage)];

	UIRefreshControl *rc = [[UIRefreshControl alloc] init];
	[rc addTarget:self action:@selector(reloadApps) forControlEvents:UIControlEventValueChanged];
	self.refreshControl = rc;

	self.installedApps = @[];
	[self reloadApps];
}

- (void)reloadApps {
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSMutableString *out = [NSMutableString string];
		int rc = spawn_helper(@[ @"list" ], nil, out);
		NSArray *parsed = @[];
		if (rc == 0 && out.length > 0) {
			id obj = [NSJSONSerialization JSONObjectWithData:[out dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
			if ([obj isKindOfClass:[NSArray class]]) {
				parsed = (NSArray *)obj;
			}
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			self.installedApps = parsed;
			[self.tableView reloadData];
			[self.refreshControl endRefreshing];
		});
	});
}

- (void)pickPackage {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	NSArray<NSString *> *types = @[
		@"com.apple.itunes.ipa",
		@"com.opa334.trollstore.tipa",
		@"public.zip-archive",
		@"public.data",
		@"public.item",
	];
	UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:types inMode:UIDocumentPickerModeImport];
#pragma clang diagnostic pop
	picker.delegate = self;
	picker.allowsMultipleSelection = NO;
	[self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
	if (urls.count > 0) {
		[self promptAndInstallURL:urls.firstObject];
	}
}

- (void)promptAndInstallURL:(NSURL *)url {
	if (!url) {
		return;
	}
	BOOL scoped = [url startAccessingSecurityScopedResource];
	NSString *filename = url.lastPathComponent ?: @"package.ipa";
	NSString *tmpPath = [NSString stringWithFormat:@"/var/tmp/darwin-drop-%u-%@", arc4random(), filename];
	NSFileManager *fm = [NSFileManager defaultManager];
	NSError *copyErr = nil;
	BOOL copied = [fm copyItemAtPath:url.path toPath:tmpPath error:&copyErr];
	if (scoped) {
		[url stopAccessingSecurityScopedResource];
	}
	if (!copied) {
		UIAlertController *err = [UIAlertController alertControllerWithTitle:@"Cannot Read File" message:copyErr.localizedDescription ?: @"Could not copy package to temp directory." preferredStyle:UIAlertControllerStyleAlert];
		[err addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[self presentViewController:err animated:YES completion:nil];
		return;
	}

	NSDictionary *attrs = [fm attributesOfItemAtPath:tmpPath error:nil];
	double mb = [attrs[NSFileSize] doubleValue] / (1024.0 * 1024.0);
	NSString *msg = [NSString stringWithFormat:@"%@\n(%.1f MB)\n\nWill be signed ad-hoc and installed persistently.", filename, mb];
	UIAlertController *confirm = [UIAlertController alertControllerWithTitle:@"Install Package?" message:msg preferredStyle:UIAlertControllerStyleAlert];
	[confirm addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(__unused UIAlertAction *a) {
		[fm removeItemAtPath:tmpPath error:nil];
	}]];
	[confirm addAction:[UIAlertAction actionWithTitle:@"Install" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
		[self runHelperSheetWithTitle:[NSString stringWithFormat:@"Installing %@", filename] args:@[ @"install", tmpPath ] cleanupPath:tmpPath];
	}]];
	[self presentViewController:confirm animated:YES completion:nil];
}

- (void)runHelperSheetWithTitle:(NSString *)title args:(NSArray<NSString *> *)args cleanupPath:(NSString *)cleanupPath {
	LogSheetController *sheet = [[LogSheetController alloc] init];
	sheet.title = title;
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:sheet];
	nav.modalInPresentation = YES;
	[self presentViewController:nav animated:YES completion:^{
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSMutableString *all = [NSMutableString string];
			int rc = spawn_helper(args, ^(NSString *line) {
				[sheet appendText:line];
			}, all);
			if (cleanupPath) {
				[[NSFileManager defaultManager] removeItemAtPath:cleanupPath error:nil];
			}
			NSString *installedBID = nil;
			for (NSString *line in [all componentsSeparatedByString:@"\n"]) {
				if ([line hasPrefix:@"INSTALLED "]) {
					NSArray *parts = [line componentsSeparatedByString:@" "];
					if (parts.count >= 2) {
						installedBID = parts[1];
					}
				}
			}
			[sheet appendText:(rc == 0 ? @"\nDone.\n" : [NSString stringWithFormat:@"\nFailed (exit %d).\n", rc])];
			[sheet finishWithSuccess:(rc == 0) bundleID:installedBID];
			[self reloadApps];
		});
	}];
}

/* ---- UITableViewDataSource / Delegate ---------------------------------------------------------- */

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
	return 2;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
	if (section == 0) {
		return @"Actions";
	}
	return [NSString stringWithFormat:@"Installed Apps (%lu)", (unsigned long)self.installedApps.count];
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
	if (section == 0) {
		return @"You can also tap any .ipa or .tipa file in Safari or Files and share it to IPA Installer.";
	}
	return self.installedApps.count == 0 ? @"No user .ipa / .tipa apps installed yet." : @"Swipe left on an app to uninstall it.";
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
	return section == 0 ? 4 : (NSInteger)self.installedApps.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
	if (indexPath.section == 0) {
		UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"action"];
		if (!cell) {
			cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"action"];
		}
		cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
		cell.textLabel.textColor = [UIColor labelColor];
		switch (indexPath.row) {
		case 0:
			cell.textLabel.text = @"Install .ipa / .tipa from Files";
			cell.textLabel.textColor = [UIColor systemBlueColor];
			cell.imageView.image = [UIImage systemImageNamed:@"square.and.arrow.down.fill"];
			cell.imageView.tintColor = [UIColor systemBlueColor];
			break;
		case 1:
			cell.textLabel.text = @"Open Sileo Package Manager";
			cell.imageView.image = [UIImage systemImageNamed:@"shippingbox.fill"];
			cell.imageView.tintColor = [UIColor systemTealColor];
			break;
		case 2:
			cell.textLabel.text = @"Refresh Icon Cache (uicache)";
			cell.imageView.image = [UIImage systemImageNamed:@"arrow.clockwise.circle.fill"];
			cell.imageView.tintColor = [UIColor systemIndigoColor];
			break;
		case 3:
			cell.textLabel.text = @"Respring";
			cell.imageView.image = [UIImage systemImageNamed:@"power.circle.fill"];
			cell.imageView.tintColor = [UIColor systemOrangeColor];
			break;
		}
		return cell;
	}

	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"app"];
	if (!cell) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"app"];
	}
	NSDictionary *app = self.installedApps[(NSUInteger)indexPath.row];
	cell.textLabel.text = app[@"name"];
	cell.detailTextLabel.text = [NSString stringWithFormat:@"v%@  •  %@", app[@"version"], app[@"bundleID"]];
	cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
	cell.accessoryType = UITableViewCellAccessoryNone;

	UIImage *raw = icon_for_app_path(app[@"path"]);
	CGSize sz = CGSizeMake(40, 40);
	UIGraphicsBeginImageContextWithOptions(sz, NO, 0);
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(0, 0, sz.width, sz.height) cornerRadius:9] addClip];
	[raw drawInRect:CGRectMake(0, 0, sz.width, sz.height)];
	cell.imageView.image = UIGraphicsGetImageFromCurrentImageContext();
	UIGraphicsEndImageContext();
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0) {
		if (indexPath.row == 0) {
			[self pickPackage];
		} else if (indexPath.row == 1) {
			Class ws = NSClassFromString(@"LSApplicationWorkspace");
			[[ws defaultWorkspace] openApplicationWithBundleID:@"org.coolstar.SileoStore"];
		} else if (indexPath.row == 2) {
			[self runHelperSheetWithTitle:@"Refresh Icon Cache" args:@[ @"uicache" ] cleanupPath:nil];
		} else if (indexPath.row == 3) {
			UIAlertController *ask = [UIAlertController alertControllerWithTitle:@"Respring?" message:@"SpringBoard will restart." preferredStyle:UIAlertControllerStyleAlert];
			[ask addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
			[ask addAction:[UIAlertAction actionWithTitle:@"Respring" style:UIAlertActionStyleDestructive handler:^(__unused UIAlertAction *a) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					spawn_helper(@[ @"respring" ], nil, nil);
				});
			}]];
			[self presentViewController:ask animated:YES completion:nil];
		}
		return;
	}

	NSDictionary *app = self.installedApps[(NSUInteger)indexPath.row];
	NSString *bid = app[@"bundleID"];
	NSString *name = app[@"name"];
	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:name message:bid preferredStyle:UIAlertControllerStyleActionSheet];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Open" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
		Class ws = NSClassFromString(@"LSApplicationWorkspace");
		[[ws defaultWorkspace] openApplicationWithBundleID:bid];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Re-register with SpringBoard" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
		[self runHelperSheetWithTitle:[NSString stringWithFormat:@"Registering %@", name] args:@[ @"reregister", bid ] cleanupPath:nil];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Uninstall" style:UIAlertActionStyleDestructive handler:^(__unused UIAlertAction *a) {
		[self runHelperSheetWithTitle:[NSString stringWithFormat:@"Uninstalling %@", name] args:@[ @"uninstall", bid ] cleanupPath:nil];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	sheet.popoverPresentationController.sourceView = [tableView cellForRowAtIndexPath:indexPath];
	[self presentViewController:sheet animated:YES completion:nil];
}

- (BOOL)tableView:(UITableView *)tableView canEditRowAtIndexPath:(NSIndexPath *)indexPath {
	return indexPath.section == 1;
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)editingStyle forRowAtIndexPath:(NSIndexPath *)indexPath {
	if (editingStyle == UITableViewCellEditingStyleDelete && indexPath.section == 1) {
		NSDictionary *app = self.installedApps[(NSUInteger)indexPath.row];
		[self runHelperSheetWithTitle:[NSString stringWithFormat:@"Uninstalling %@", app[@"name"]] args:@[ @"uninstall", app[@"bundleID"] ] cleanupPath:nil];
	}
}

@end

/* ---- AppDelegate & entry ----------------------------------------------------------------------- */

@interface InstallerAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic, strong) InstallerViewController *rootVC;
@end

@implementation InstallerAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	self.rootVC = [[InstallerViewController alloc] init];
	self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:self.rootVC];
	[self.window makeKeyAndVisible];
	return YES;
}

- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary<UIApplicationOpenURLOptionsKey, id> *)options {
	if (url.isFileURL) {
		dispatch_async(dispatch_get_main_queue(), ^{
			[self.rootVC promptAndInstallURL:url];
		});
		return YES;
	}
	return NO;
}

@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([InstallerAppDelegate class]));
	}
}
