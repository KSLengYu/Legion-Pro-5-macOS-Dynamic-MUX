// Copyright 2026 KSLengYu
// SPDX-License-Identifier: Apache-2.0

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOMessage.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <unistd.h>

static NSString *const kPrefAutoReturnKey = @"AutoReturnIgpuBeforeSleep";
static NSString *const kMuxCliPath = @"/usr/local/bin/legion-mux";
static NSString *const kSudoPath = @"/usr/bin/sudo";
static NSString *const kDgpuListPath = @"/Library/GPUBundles/nvmtl-dgpu.txt";
static NSString *const kReleaseApiURL = @"https://api.github.com/repos/KSLengYu/Legion-Pro-5-macOS-Dynamic-MUX/releases/latest";
static NSString *const kReleasePageURL = @"https://github.com/KSLengYu/Legion-Pro-5-macOS-Dynamic-MUX/releases/latest";
static NSString *const kLaunchAgentLabel = @"com.kslengyu.legionmux.menu";
static NSString *const kLsRegisterPath = @"/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister";

static int sysctl_int_or(const char *name, int fallback)
{
    int val = fallback;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) != 0 || len != sizeof(val))
        return fallback;
    return val;
}

static int current_display_hz(BOOL allowKernelMeasure, int cachedHz)
{
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    double rate = mode ? CGDisplayModeGetRefreshRate(mode) : 0.0;
    if (mode) CGDisplayModeRelease(mode);
    if (rate > 1.0)
        return (int)(rate + 0.5);
    if (allowKernelMeasure) {
        int hz100 = sysctl_int_or("debug.xeintelfb_hw_hz", 0);
        if (hz100 > 0)
            return (hz100 + 50) / 100;
    }
    return cachedHz;
}

static void append_log(NSString *line)
{
    NSString *logPath = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/LegionMuxMenu.log"];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *dir = [logPath stringByDeletingLastPathComponent];
    if (![fm fileExistsAtPath:dir])
        [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];

    NSDateFormatter *df = [[NSDateFormatter alloc] init];
    df.dateFormat = @"yyyy-MM-dd HH:mm:ss";
    NSString *entry = [NSString stringWithFormat:@"%@ %@\n", [df stringFromDate:[NSDate date]], line];
    NSData *data = [entry dataUsingEncoding:NSUTF8StringEncoding];
    if (!data)
        return;

    if (![fm fileExistsAtPath:logPath]) {
        [data writeToFile:logPath atomically:YES];
        return;
    }
    NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:logPath];
    if (fh) {
        [fh seekToEndOfFile];
        [fh writeData:data];
        [fh closeFile];
    }
}

@interface AppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSMenuItem *ownerItem;
@property (nonatomic, strong) NSMenuItem *powerItem;
@property (nonatomic, strong) NSMenuItem *igpuItem;
@property (nonatomic, strong) NSMenuItem *switchItem;
@property (nonatomic, strong) NSMenu *appsMenu;
@property (nonatomic, strong) NSMenuItem *autoReturnItem;
@property (nonatomic, strong) NSMenuItem *updateItem;
@property (nonatomic, assign) BOOL checkingUpdate;
@property (nonatomic, strong) NSImage *trayIgpuImage;
@property (nonatomic, strong) NSImage *trayHybridImage;
@property (nonatomic, strong) NSImage *trayDgpuImage;
@property (nonatomic, strong) NSTimer *pollTimer;
@property (nonatomic, strong) dispatch_queue_t switchQueue;
@property (nonatomic, assign) BOOL switching;
@property (nonatomic, assign) int lastKnownHz;
@property (nonatomic, assign) io_connect_t rootPort;
@property (nonatomic, assign) IONotificationPortRef notifyPort;
@property (nonatomic, assign) io_object_t notifierObject;
- (void)handlePowerMessage:(natural_t)messageType argument:(void *)messageArgument;
@end

static void power_callback(void *refCon, io_service_t service, natural_t messageType, void *messageArgument)
{
    (void)service;
    AppDelegate *delegate = (__bridge AppDelegate *)refCon;
    if (delegate)
        [delegate handlePowerMessage:messageType argument:messageArgument];
}

@implementation AppDelegate

- (NSImage *)loadTemplateTrayImageNamed:(NSString *)name
{
    NSImage *img = [[NSBundle mainBundle] imageForResource:name];
    if (img) {
        img.template = YES; // Do NOT resize(); AppKit selects 1x/@2x automatically
        return img;
    }
    return nil;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{ kPrefAutoReturnKey : @YES }];
    self.switchQueue = dispatch_queue_create("com.kslengyu.legionmux.switch", DISPATCH_QUEUE_SERIAL);

    self.trayIgpuImage = [self loadTemplateTrayImageNamed:@"trayIgpuTemplate"];
    self.trayHybridImage = [self loadTemplateTrayImageNamed:@"trayHybridTemplate"];
    self.trayDgpuImage = [self loadTemplateTrayImageNamed:@"trayDgpuTemplate"];

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    if (btn) {
        NSImage *img = self.trayIgpuImage;
        if (!img) {
            if (@available(macOS 11.0, *)) {
                img = [NSImage imageWithSystemSymbolName:@"display" accessibilityDescription:@"MUX"];
                if (img)
                    img.template = YES;
            }
        }
        if (img) {
            btn.image = img;
            btn.imagePosition = NSImageLeading;
        }
        btn.title = @"MUX";
    }

    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"LegionMux"];
    menu.autoenablesItems = NO;

    self.ownerItem = [[NSMenuItem alloc] initWithTitle:@"内屏显卡: 检测中…" action:nil keyEquivalent:@""];
    self.ownerItem.enabled = NO;
    [menu addItem:self.ownerItem];

    self.powerItem = [[NSMenuItem alloc] initWithTitle:@"独显电源: 检测中…" action:nil keyEquivalent:@""];
    self.powerItem.enabled = NO;
    [menu addItem:self.powerItem];

    self.igpuItem = [[NSMenuItem alloc] initWithTitle:@"核显输出: --" action:nil keyEquivalent:@""];
    self.igpuItem.enabled = NO;
    [menu addItem:self.igpuItem];

    [menu addItem:[NSMenuItem separatorItem]];

    self.switchItem = [[NSMenuItem alloc] initWithTitle:@"切换显卡" action:@selector(onToggleMux:) keyEquivalent:@""];
    self.switchItem.target = self;
    [menu addItem:self.switchItem];

    NSMenuItem *appsTopItem = [[NSMenuItem alloc] initWithTitle:@"应用显卡分配 (Optimus)" action:nil keyEquivalent:@""];
    self.appsMenu = [[NSMenu alloc] initWithTitle:@"应用显卡分配"];
    self.appsMenu.autoenablesItems = NO;
    self.appsMenu.delegate = self;
    appsTopItem.submenu = self.appsMenu;
    [menu addItem:appsTopItem];

    [menu addItem:[NSMenuItem separatorItem]];

    self.autoReturnItem = [[NSMenuItem alloc] initWithTitle:@"睡眠前自动切回核显" action:@selector(onToggleAutoReturn:) keyEquivalent:@""];
    self.autoReturnItem.target = self;
    self.autoReturnItem.state = [[NSUserDefaults standardUserDefaults] boolForKey:kPrefAutoReturnKey]
                                    ? NSControlStateValueOn
                                    : NSControlStateValueOff;
    [menu addItem:self.autoReturnItem];

    NSMenuItem *refreshItem = [[NSMenuItem alloc] initWithTitle:@"刷新状态" action:@selector(onRefresh:) keyEquivalent:@""];
    refreshItem.target = self;
    [menu addItem:refreshItem];

    self.updateItem = [[NSMenuItem alloc] initWithTitle:@"检查更新…" action:@selector(onCheckForUpdates:) keyEquivalent:@""];
    self.updateItem.target = self;
    [menu addItem:self.updateItem];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"退出 LegionMux" action:@selector(terminate:) keyEquivalent:@"q"];
    quitItem.target = NSApp;
    [menu addItem:quitItem];

    menu.delegate = self;
    self.statusItem.menu = menu;

    IONotificationPortRef nport = NULL;
    io_object_t notifier = IO_OBJECT_NULL;
    io_connect_t port = IORegisterForSystemPower((__bridge void *)self, &nport, power_callback, &notifier);
    if (port != IO_OBJECT_NULL && nport != NULL) {
        self.rootPort = port;
        self.notifyPort = nport;
        self.notifierObject = notifier;
        CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(nport), kCFRunLoopCommonModes);
        append_log(@"started: registered IORegisterForSystemPower");
    } else {
        append_log(@"started: WARNING IORegisterForSystemPower failed");
    }

    self.lastKnownHz = (sysctl_int_or("debug.xeintelfb_promotion", 1) == 0) ? 165 : 0;
    [self refreshStatusAllowKernelMeasure:NO];
    self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0
                                                      target:self
                                                    selector:@selector(refreshStatus)
                                                    userInfo:nil
                                                     repeats:YES];
}

- (void)applicationWillTerminate:(NSNotification *)notification
{
    (void)notification;
    [self.pollTimer invalidate];
    self.pollTimer = nil;
    if (self.notifyPort) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(self.notifyPort), kCFRunLoopCommonModes);
        IODeregisterForSystemPower(&_notifierObject);
        IOServiceClose(self.rootPort);
        IONotificationPortDestroy(self.notifyPort);
        self.notifyPort = NULL;
        self.rootPort = IO_OBJECT_NULL;
        self.notifierObject = IO_OBJECT_NULL;
    }
    append_log(@"terminated cleanly");
}

- (void)refreshStatus
{
    [self refreshStatusAllowKernelMeasure:NO];
}

- (void)menuWillOpen:(NSMenu *)menu
{
    if (menu == self.appsMenu) {
        [self rebuildAppsMenu];
        return;
    }
    [self refreshStatusAllowKernelMeasure:YES];
}

- (void)refreshStatusAllowKernelMeasure:(BOOL)allowKernelMeasure
{
    int mux = sysctl_int_or("debug.legionhybrid_mux_state", 0);
    int rtd3 = sysctl_int_or("debug.legionhybrid_rtd3_state", -1);
    int bl = sysctl_int_or("debug.xeintelfb_brightness", -1);
    int hz = (mux == 1) ? current_display_hz(allowKernelMeasure, self.lastKnownHz) : 0;
    if (hz > 0)
        self.lastKnownHz = hz;

    NSStatusBarButton *btn = self.statusItem.button;
    if (btn) {
        NSImage *trayImg = self.trayIgpuImage;
        if (mux == 2) {
            trayImg = self.trayDgpuImage ?: self.trayIgpuImage;
        } else if (mux == 1) {
            trayImg = (rtd3 == 3) ? self.trayIgpuImage : (self.trayHybridImage ?: self.trayIgpuImage);
        }
        if (trayImg)
            btn.image = trayImg;
        if (self.switching) {
            btn.title = @"MUX…";
        } else if (mux == 2) {
            btn.title = @"RTX 5070";
        } else if (mux == 1) {
            btn.title = (rtd3 == 3) ? @"iGPU" : @"iGPU·D0";
        } else {
            btn.title = @"MUX?";
        }
    }

    if (mux == 2) {
        self.ownerItem.title = @"内屏显卡: NVIDIA RTX 5070";
        self.igpuItem.hidden = YES;
        self.switchItem.title = self.switching ? @"正在切换…" : @"切换至 Intel 核显";
        self.switchItem.enabled = !self.switching;
    } else if (mux == 1) {
        self.ownerItem.title = @"内屏显卡: Intel 核显 (iGPU)";
        self.igpuItem.hidden = NO;
        int pct = (bl >= 0) ? (bl + 5) / 10 : -1;
        if (hz > 0 && pct >= 0)
            self.igpuItem.title = [NSString stringWithFormat:@"核显输出: %d Hz · 亮度 %d%%", hz, pct];
        else
            self.igpuItem.title = @"核显输出: 在线";
        self.switchItem.title = self.switching ? @"正在切换…" : @"切换至 RTX 5070 独显";
        self.switchItem.enabled = !self.switching;
    } else {
        self.ownerItem.title = @"内屏显卡: 未知";
        self.igpuItem.hidden = YES;
        self.switchItem.title = @"切换不可用";
        self.switchItem.enabled = NO;
    }

    if (rtd3 == 3) {
        self.powerItem.title = @"独显电源: D3cold (0W 休眠)";
    } else if (rtd3 == 0) {
        self.powerItem.title = @"独显电源: D0 (运行中)";
    } else {
        self.powerItem.title = @"独显电源: 未知";
    }
}

- (void)onRefresh:(id)sender
{
    (void)sender;
    [self refreshStatusAllowKernelMeasure:YES];
}

- (void)onToggleAutoReturn:(id)sender
{
    (void)sender;
    BOOL next = ![[NSUserDefaults standardUserDefaults] boolForKey:kPrefAutoReturnKey];
    [[NSUserDefaults standardUserDefaults] setBool:next forKey:kPrefAutoReturnKey];
    self.autoReturnItem.state = next ? NSControlStateValueOn : NSControlStateValueOff;
    append_log([NSString stringWithFormat:@"auto-return before sleep = %d", (int)next]);
}

- (int)runMuxArgs:(NSArray<NSString *> *)args output:(NSString **)outText
{
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:kSudoPath];
    NSMutableArray<NSString *> *fullArgs = [NSMutableArray arrayWithObjects:@"-n", kMuxCliPath, nil];
    [fullArgs addObjectsFromArray:args];
    task.arguments = fullArgs;
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = pipe;

    NSError *err = nil;
    NSString *cmdDesc = [args componentsJoinedByString:@" "];
    if (![task launchAndReturnError:&err]) {
        NSString *msg = [NSString stringWithFormat:@"launch failed: %@", err.localizedDescription ?: @"unknown"];
        if (outText) *outText = msg;
        append_log([NSString stringWithFormat:@"cmd %@ -> %@", cmdDesc, msg]);
        return -1;
    }
    NSData *data = [[pipe fileHandleForReading] readDataToEndOfFile];
    [task waitUntilExit];
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    text = [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (outText) *outText = text;
    int status = task.terminationStatus;
    append_log([NSString stringWithFormat:@"cmd %@ -> rc=%d output=%@", cmdDesc, status, text.length ? text : @"(empty)"]);
    return status;
}

- (int)runMuxSubcommand:(NSString *)subcmd output:(NSString **)outText
{
    return [self runMuxArgs:@[ subcmd ] output:outText];
}

static NSString *strip_trailing_app_slash(NSString *s)
{
    NSString *res = s;
    while (res.length > 1 && [res hasSuffix:@"/"]) {
        if (res.length >= 5 && [[[res substringFromIndex:res.length - 5] lowercaseString] isEqualToString:@".app/"])
            res = [res substringToIndex:res.length - 1];
        else
            break;
    }
    return res;
}

- (NSArray<NSString *> *)loadDgpuWhitelistEntries
{
    NSError *err = nil;
    NSString *content = [NSString stringWithContentsOfFile:kDgpuListPath encoding:NSUTF8StringEncoding error:&err];
    if (!content.length)
        return @[];
    NSMutableArray<NSString *> *items = [NSMutableArray array];
    NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
    for (NSString *rawLine in [content componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *line = [rawLine stringByTrimmingCharactersInSet:ws];
        if (!line.length || [line hasPrefix:@"#"])
            continue;
        [items addObject:line];
    }
    return items;
}

- (NSArray<NSString *> *)matchingWhitelistEntriesForAppURL:(NSURL *)bundleURL whitelist:(NSArray<NSString *> *)entries
{
    if (!bundleURL || !entries.count)
        return @[];
    NSString *rawPath = strip_trailing_app_slash(bundleURL.path ?: @"");
    NSString *realPath = strip_trailing_app_slash(bundleURL.URLByResolvingSymlinksInPath.path ?: @"");
    NSString *baseApp = bundleURL.lastPathComponent ?: @"";
    NSBundle *bnd = [NSBundle bundleWithURL:bundleURL];
    NSString *execName = bnd.executableURL.lastPathComponent ?: @"";

    NSMutableArray<NSString *> *matches = [NSMutableArray array];
    for (NSString *raw in entries) {
        NSString *entry = strip_trailing_app_slash(raw);
        BOOL isApp = [[entry lowercaseString] hasSuffix:@".app"];
        if (isApp) {
            if ((rawPath.length && [entry caseInsensitiveCompare:rawPath] == NSOrderedSame) ||
                (realPath.length && [entry caseInsensitiveCompare:realPath] == NSOrderedSame) ||
                (baseApp.length && [entry caseInsensitiveCompare:baseApp] == NSOrderedSame)) {
                [matches addObject:raw];
            }
        } else {
            if (execName.length && [entry isEqualToString:execName]) {
                [matches addObject:raw];
            }
        }
    }
    return matches;
}

static NSString *friendly_label_for_entry(NSString *entry)
{
    NSString *clean = strip_trailing_app_slash(entry);
    if ([[clean lowercaseString] hasSuffix:@".app"]) {
        NSString *name = [[clean lastPathComponent] stringByDeletingPathExtension];
        if (name.length)
            return [NSString stringWithFormat:@"%@ (%@)", name, clean];
    }
    return entry;
}

- (void)rebuildAppsMenu
{
    [self.appsMenu removeAllItems];
    NSArray<NSString *> *whitelist = [self loadDgpuWhitelistEntries];

    // Section 1: Active RTX 5070 consumers (never wake D3cold)
    NSMenuItem *sec1 = [[NSMenuItem alloc] initWithTitle:@"正在使用 RTX 5070" action:nil keyEquivalent:@""];
    sec1.enabled = NO;
    [self.appsMenu addItem:sec1];

    int rtd3 = sysctl_int_or("debug.legionhybrid_rtd3_state", -1);
    if (rtd3 == 3) {
        NSMenuItem *idle = [[NSMenuItem alloc] initWithTitle:@"  独显已休眠 (D3cold 0W，无应用占用)" action:nil keyEquivalent:@""];
        idle.enabled = NO;
        [self.appsMenu addItem:idle];
    } else {
        NSString *jsonText = nil;
        int rc = [self runMuxArgs:@[ @"app", @"active", @"--json" ] output:&jsonText];
        NSArray *rows = nil;
        if (rc == 0 && jsonText.length) {
            id obj = [NSJSONSerialization JSONObjectWithData:[jsonText dataUsingEncoding:NSUTF8StringEncoding]
                                                     options:0
                                                       error:nil];
            if ([obj isKindOfClass:[NSArray class]])
                rows = (NSArray *)obj;
        }
        if (rc != 0) {
            NSMenuItem *errItem = [[NSMenuItem alloc] initWithTitle:@"  无法读取占用状态" action:nil keyEquivalent:@""];
            errItem.enabled = NO;
            [self.appsMenu addItem:errItem];
        } else if (!rows.count) {
            NSMenuItem *noneItem = [[NSMenuItem alloc] initWithTitle:@"  当前无应用占用独显 (等待自动休眠)" action:nil keyEquivalent:@""];
            noneItem.enabled = NO;
            [self.appsMenu addItem:noneItem];
        } else {
            NSMutableDictionary<NSString *, NSMutableDictionary *> *groups = [NSMutableDictionary dictionary];
            NSMutableArray<NSString *> *order = [NSMutableArray array];
            for (id item in rows) {
                if (![item isKindOfClass:[NSDictionary class]])
                    continue;
                NSDictionary *d = (NSDictionary *)item;
                NSNumber *pidNum = [d[@"pid"] isKindOfClass:[NSNumber class]] ? d[@"pid"] : @0;
                NSString *name = [d[@"name"] isKindOfClass:[NSString class]] ? d[@"name"] : @"?";
                NSString *appPath = [d[@"app"] isKindOfClass:[NSString class]] ? d[@"app"] : nil;
                NSString *key = appPath.length ? [NSString stringWithFormat:@"app:%@", [appPath lowercaseString]]
                                               : [NSString stringWithFormat:@"pid:%@", pidNum];
                NSMutableDictionary *grp = groups[key];
                if (!grp) {
                    NSString *disp = appPath.length ? [[appPath lastPathComponent] stringByDeletingPathExtension] : name;
                    grp = [@{
                        @"name": disp.length ? disp : name,
                        @"app": appPath ?: @"",
                        @"pids": [NSMutableArray array],
                    } mutableCopy];
                    groups[key] = grp;
                    [order addObject:key];
                }
                [(NSMutableArray *)grp[@"pids"] addObject:pidNum];
            }
            for (NSString *key in order) {
                NSDictionary *grp = groups[key];
                NSString *disp = grp[@"name"];
                NSArray<NSNumber *> *pids = grp[@"pids"];
                NSString *suffix = (pids.count > 1)
                    ? [NSString stringWithFormat:@"(%lu 个进程)", (unsigned long)pids.count]
                    : [NSString stringWithFormat:@"(PID %@)", pids.firstObject ?: @0];
                NSMenuItem *ai = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"● %@ %@", disp, suffix]
                                                            action:@selector(onClickActiveDgpuApp:)
                                                     keyEquivalent:@""];
                ai.target = self;
                ai.representedObject = grp;
                [self.appsMenu addItem:ai];
            }
        }
    }

    [self.appsMenu addItem:[NSMenuItem separatorItem]];

    // Section 2: Running GUI apps
    NSMenuItem *sec2 = [[NSMenuItem alloc] initWithTitle:@"运行中的应用（点击切换核显 / 独显）" action:nil keyEquivalent:@""];
    sec2.enabled = NO;
    [self.appsMenu addItem:sec2];

    NSMutableSet<NSString *> *seenPaths = [NSMutableSet set];
    NSMutableArray<NSRunningApplication *> *runningApps = [NSMutableArray array];
    for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
        if (app.activationPolicy != NSApplicationActivationPolicyRegular)
            continue;
        if ([app.bundleIdentifier isEqualToString:@"com.apple.finder"])
            continue;
        if (!app.bundleURL || !app.bundleURL.path.length)
            continue;
        NSString *p = app.bundleURL.path;
        if ([seenPaths containsObject:p])
            continue;
        [seenPaths addObject:p];
        [runningApps addObject:app];
    }
    [runningApps sortUsingComparator:^NSComparisonResult(NSRunningApplication *a, NSRunningApplication *b) {
        NSString *na = a.localizedName ?: a.bundleURL.lastPathComponent ?: @"";
        NSString *nb = b.localizedName ?: b.bundleURL.lastPathComponent ?: @"";
        return [na localizedCaseInsensitiveCompare:nb];
    }];

    if (!runningApps.count) {
        NSMenuItem *empty = [[NSMenuItem alloc] initWithTitle:@"  无运行中的前台应用" action:nil keyEquivalent:@""];
        empty.enabled = NO;
        [self.appsMenu addItem:empty];
    } else {
        for (NSRunningApplication *app in runningApps) {
            NSString *disp = app.localizedName ?: [[app.bundleURL lastPathComponent] stringByDeletingPathExtension];
            NSArray<NSString *> *matches = [self matchingWhitelistEntriesForAppURL:app.bundleURL whitelist:whitelist];
            BOOL onDgpu = (matches.count > 0);
            NSString *title = [NSString stringWithFormat:@"%@  —  %@", disp, onDgpu ? @"RTX 5070" : @"Intel 核显"];
            NSMenuItem *ri = [[NSMenuItem alloc] initWithTitle:title
                                                        action:@selector(onToggleRunningAppGpu:)
                                                 keyEquivalent:@""];
            ri.target = self;
            ri.state = onDgpu ? NSControlStateValueOn : NSControlStateValueOff;
            if (app.icon) {
                NSImage *ic = [app.icon copy];
                ic.size = NSMakeSize(16, 16);
                ri.image = ic;
            }
            ri.representedObject = @{
                @"url": app.bundleURL,
                @"name": disp ?: @"",
                @"onDgpu": @(onDgpu),
                @"matches": matches,
            };
            [self.appsMenu addItem:ri];
        }
    }

    [self.appsMenu addItem:[NSMenuItem separatorItem]];

    // Section 3: Manage whitelist submenu
    NSMenuItem *wlTop = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"管理独显白名单 (%lu 项)", (unsigned long)whitelist.count]
                                                   action:nil
                                            keyEquivalent:@""];
    NSMenu *wlMenu = [[NSMenu alloc] initWithTitle:@"独显白名单"];
    wlMenu.autoenablesItems = NO;
    if (!whitelist.count) {
        NSMenuItem *none = [[NSMenuItem alloc] initWithTitle:@"(白名单为空，全部应用默认使用核显)" action:nil keyEquivalent:@""];
        none.enabled = NO;
        [wlMenu addItem:none];
    } else {
        NSMenuItem *hint = [[NSMenuItem alloc] initWithTitle:@"点击条目可移出独显白名单" action:nil keyEquivalent:@""];
        hint.enabled = NO;
        [wlMenu addItem:hint];
        [wlMenu addItem:[NSMenuItem separatorItem]];
        for (NSString *entry in whitelist) {
            NSMenuItem *wi = [[NSMenuItem alloc] initWithTitle:friendly_label_for_entry(entry)
                                                        action:@selector(onRemoveWhitelistEntry:)
                                                 keyEquivalent:@""];
            wi.target = self;
            wi.representedObject = entry;
            [wlMenu addItem:wi];
        }
    }
    wlTop.submenu = wlMenu;
    [self.appsMenu addItem:wlTop];

    [self.appsMenu addItem:[NSMenuItem separatorItem]];

    // Section 4: Actions
    NSMenuItem *addItem = [[NSMenuItem alloc] initWithTitle:@"添加应用程序到独显…" action:@selector(onAddAppToDgpu:) keyEquivalent:@""];
    addItem.target = self;
    [self.appsMenu addItem:addItem];

    NSMenuItem *onceItem = [[NSMenuItem alloc] initWithTitle:@"使用 RTX 5070 单次启动应用…" action:@selector(onLaunchAppOnceOnDgpu:) keyEquivalent:@""];
    onceItem.target = self;
    [self.appsMenu addItem:onceItem];
}

- (NSArray<NSRunningApplication *> *)runningInstancesMatchingBundleURL:(NSURL *)url
{
    if (!url || !url.path.length)
        return @[];
    NSString *target = strip_trailing_app_slash(url.URLByResolvingSymlinksInPath.path ?: url.path);
    NSMutableArray<NSRunningApplication *> *found = [NSMutableArray array];
    for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
        if (!app.bundleURL || !app.bundleURL.path.length)
            continue;
        NSString *ap = strip_trailing_app_slash(app.bundleURL.URLByResolvingSymlinksInPath.path ?: app.bundleURL.path);
        if ([ap caseInsensitiveCompare:target] == NSOrderedSame)
            [found addObject:app];
    }
    return found;
}

- (void)waitForAppsTerminated:(NSArray<NSRunningApplication *> *)apps relaunchURL:(NSURL *)url remainingTicks:(int)ticks
{
    BOOL anyAlive = NO;
    for (NSRunningApplication *app in apps) {
        if (!app.terminated) {
            anyAlive = YES;
            break;
        }
    }
    if (!anyAlive || ticks <= 0) {
        NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
        [[NSWorkspace sharedWorkspace] openApplicationAtURL:url
                                              configuration:cfg
                                          completionHandler:^(NSRunningApplication *app, NSError *error) {
            (void)app;
            if (error) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self showWarningTitle:@"重新启动应用失败" text:error.localizedDescription ?: @"未知错误"];
                });
            }
        }];
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(100 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        [self waitForAppsTerminated:apps relaunchURL:url remainingTicks:ticks - 1];
    });
}

- (void)showWarningTitle:(NSString *)title text:(NSString *)text
{
    [NSApp activate];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = text ?: @"";
    [alert runModal];
}

- (void)promptRestartAppAtURL:(NSURL *)url name:(NSString *)name switchedToDgpu:(BOOL)toDgpu
{
    NSArray<NSRunningApplication *> *instances = [self runningInstancesMatchingBundleURL:url];
    NSString *targetGpu = toDgpu ? @"NVIDIA RTX 5070" : @"Intel 核显";
    [NSApp activate];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    if (url.path.length) {
        NSImage *appIcon = [[NSWorkspace sharedWorkspace] iconForFile:url.path];
        if (appIcon)
            alert.icon = appIcon;
    }
    alert.messageText = [NSString stringWithFormat:@"已将「%@」设为 %@", name, targetGpu];
    if (instances.count) {
        alert.informativeText = @"已运行的应用需重启后才会切换显卡，是否现在重启该应用？";
        [alert addButtonWithTitle:@"立即重启"];
        [alert addButtonWithTitle:@"稍后手动重启"];
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            for (NSRunningApplication *app in instances)
                [app terminate];
            [self waitForAppsTerminated:instances relaunchURL:url remainingTicks:30];
        }
    } else {
        alert.informativeText = @"下次启动该应用时生效。";
        [alert addButtonWithTitle:@"好的"];
        [alert runModal];
    }
}

- (void)onClickActiveDgpuApp:(NSMenuItem *)sender
{
    NSDictionary *grp = sender.representedObject;
    if (![grp isKindOfClass:[NSDictionary class]])
        return;
    NSString *name = grp[@"name"] ?: @"该应用";
    NSString *appPath = grp[@"app"] ?: @"";
    NSArray<NSNumber *> *pids = grp[@"pids"] ?: @[];

    [NSApp activate];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    if (appPath.length) {
        NSImage *appIcon = [[NSWorkspace sharedWorkspace] iconForFile:appPath];
        if (appIcon)
            alert.icon = appIcon;
    }
    alert.messageText = [NSString stringWithFormat:@"是否退出「%@」以释放 RTX 5070？", name];
    alert.informativeText = appPath.length
        ? [NSString stringWithFormat:@"路径: %@\n共 %lu 个占用独显的进程。", appPath, (unsigned long)pids.count]
        : [NSString stringWithFormat:@"将发送 SIGTERM 至 PID %@。", pids.firstObject ?: @0];
    [alert addButtonWithTitle:@"退出应用"];
    [alert addButtonWithTitle:@"取消"];
    if ([alert runModal] != NSAlertFirstButtonReturn)
        return;

    BOOL sentTerminate = NO;
    if (appPath.length) {
        NSArray<NSRunningApplication *> *instances = [self runningInstancesMatchingBundleURL:[NSURL fileURLWithPath:appPath]];
        for (NSRunningApplication *app in instances) {
            [app terminate];
            sentTerminate = YES;
        }
    }
    if (!sentTerminate) {
        for (NSNumber *pidNum in pids) {
            pid_t p = (pid_t)pidNum.intValue;
            if (p > 1)
                (void)kill(p, SIGTERM);
        }
    }
    [self refreshStatusAllowKernelMeasure:NO];
}

- (void)onToggleRunningAppGpu:(NSMenuItem *)sender
{
    NSDictionary *info = sender.representedObject;
    if (![info isKindOfClass:[NSDictionary class]])
        return;
    NSURL *url = info[@"url"];
    NSString *name = info[@"name"] ?: @"应用";
    BOOL onDgpu = [info[@"onDgpu"] boolValue];
    NSArray<NSString *> *matches = info[@"matches"] ?: @[];

    NSString *output = nil;
    int rc = 0;
    if (onDgpu) {
        NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:@"app", @"remove", nil];
        [args addObjectsFromArray:matches];
        rc = [self runMuxArgs:args output:&output];
    } else {
        rc = [self runMuxArgs:@[ @"app", @"add", url.path ] output:&output];
    }
    if (rc != 0) {
        [self showWarningTitle:@"更新应用显卡配置失败" text:[NSString stringWithFormat:@"退出码: %d\n%@", rc, output ?: @""]];
        return;
    }
    [self promptRestartAppAtURL:url name:name switchedToDgpu:!onDgpu];
}

- (void)onRemoveWhitelistEntry:(NSMenuItem *)sender
{
    NSString *entry = sender.representedObject;
    if (![entry isKindOfClass:[NSString class]] || !entry.length)
        return;
    [NSApp activate];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = @"移出独显白名单？";
    alert.informativeText = [NSString stringWithFormat:@"条目: %@\n移出后该应用将默认使用 Intel 核显（重启应用后生效）。", entry];
    [alert addButtonWithTitle:@"移出"];
    [alert addButtonWithTitle:@"取消"];
    if ([alert runModal] != NSAlertFirstButtonReturn)
        return;
    NSString *output = nil;
    int rc = [self runMuxArgs:@[ @"app", @"remove", entry ] output:&output];
    if (rc != 0)
        [self showWarningTitle:@"移出失败" text:[NSString stringWithFormat:@"退出码: %d\n%@", rc, output ?: @""]];
}

- (void)onAddAppToDgpu:(id)sender
{
    (void)sender;
    [NSApp activate];
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.directoryURL = [NSURL fileURLWithPath:@"/Applications"];
    panel.allowedContentTypes = @[ UTTypeApplicationBundle ];
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = NO;
    panel.prompt = @"加入独显";
    if ([panel runModal] != NSModalResponseOK || !panel.URL)
        return;
    NSURL *url = panel.URL;
    NSString *name = [[url lastPathComponent] stringByDeletingPathExtension];
    NSString *output = nil;
    int rc = [self runMuxArgs:@[ @"app", @"add", url.path ] output:&output];
    if (rc != 0) {
        [self showWarningTitle:@"添加应用失败" text:[NSString stringWithFormat:@"退出码: %d\n%@", rc, output ?: @""]];
        return;
    }
    [self promptRestartAppAtURL:url name:name switchedToDgpu:YES];
}

- (void)onLaunchAppOnceOnDgpu:(id)sender
{
    (void)sender;
    [NSApp activate];
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.directoryURL = [NSURL fileURLWithPath:@"/Applications"];
    panel.allowedContentTypes = @[ UTTypeApplicationBundle ];
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = NO;
    panel.allowsMultipleSelection = NO;
    panel.prompt = @"用独显启动";
    if ([panel runModal] != NSModalResponseOK || !panel.URL)
        return;
    NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.environment = @{ @"NVMTL_GPU" : @"nvidia" };
    cfg.createsNewApplicationInstance = YES;
    [[NSWorkspace sharedWorkspace] openApplicationAtURL:panel.URL
                                          configuration:cfg
                                      completionHandler:^(NSRunningApplication *app, NSError *error) {
        (void)app;
        if (error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [self showWarningTitle:@"启动应用失败" text:error.localizedDescription ?: @"未知错误"];
            });
        }
    }];
}

static NSComparisonResult compare_semver(NSString *a, NSString *b)
{
    NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    NSArray<NSString *> *(^parts)(NSString *) = ^NSArray<NSString *> *(NSString *raw) {
        NSString *s = [raw ?: @"" stringByTrimmingCharactersInSet:ws];
        if ([s hasPrefix:@"v"] || [s hasPrefix:@"V"])
            s = [s substringFromIndex:1];
        NSRange cut = [s rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"-+"]];
        if (cut.location != NSNotFound)
            s = [s substringToIndex:cut.location];
        NSArray<NSString *> *segs = [s componentsSeparatedByString:@"."];
        return segs;
    };
    NSArray<NSString *> *pa = parts(a);
    NSArray<NSString *> *pb = parts(b);
    for (NSUInteger i = 0; i < 3; i++) {
        NSInteger va = (i < pa.count) ? pa[i].integerValue : 0;
        NSInteger vb = (i < pb.count) ? pb[i].integerValue : 0;
        if (va < vb) return NSOrderedAscending;
        if (va > vb) return NSOrderedDescending;
    }
    return NSOrderedSame;
}

static BOOL is_trusted_download_url(NSString *urlStr)
{
    if (![urlStr isKindOfClass:[NSString class]] || !urlStr.length)
        return NO;
    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url || !url.scheme || !url.host)
        return NO;
    if ([[url.scheme lowercaseString] isEqualToString:@"https"] == NO)
        return NO;
    NSString *host = [url.host lowercaseString];
    if ([host isEqualToString:@"github.com"])
        return [url.path hasPrefix:@"/KSLengYu/Legion-Pro-5-macOS-Dynamic-MUX/"];
    if ([host isEqualToString:@"objects.githubusercontent.com"] ||
        [host isEqualToString:@"release-assets.githubusercontent.com"])
        return YES;
    return NO;
}

static int run_tool(NSString *exePath, NSArray<NSString *> *args, NSString **outText)
{
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:exePath];
    task.arguments = args ?: @[];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = pipe;
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        if (outText) *outText = err.localizedDescription ?: @"launch failed";
        return -1;
    }
    NSData *data = [[pipe fileHandleForReading] readDataToEndOfFile];
    [task waitUntilExit];
    if (outText) {
        NSString *s = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
        *outText = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    }
    return task.terminationStatus;
}

- (void)setUpdateBusy:(BOOL)busy title:(NSString *)title
{
    self.checkingUpdate = busy;
    self.updateItem.title = title ?: @"检查更新…";
    self.updateItem.enabled = !busy;
}

- (void)onCheckForUpdates:(id)sender
{
    (void)sender;
    if (self.checkingUpdate)
        return;
    [self setUpdateBusy:YES title:@"正在检查更新…"];

    NSString *curVer = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0.0.0";
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 15.0;
    cfg.timeoutIntervalForResource = 20.0;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:kReleaseApiURL]];
    [req setValue:@"application/vnd.github+json" forHTTPHeaderField:@"Accept"];
    [req setValue:[NSString stringWithFormat:@"LegionMuxMenu/%@", curVer] forHTTPHeaderField:@"User-Agent"];

    NSURLSessionDataTask *task = [session dataTaskWithRequest:req
                                            completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self setUpdateBusy:NO title:@"检查更新…"];
            NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
            if (error || !http || http.statusCode != 200 || !data.length) {
                NSString *detail = error ? (error.localizedDescription ?: @"网络错误")
                                         : [NSString stringWithFormat:@"GitHub API 返回 HTTP %ld", (long)(http ? http.statusCode : 0)];
                append_log([NSString stringWithFormat:@"update check failed: %@", detail]);
                [NSApp activate];
                NSAlert *alert = [[NSAlert alloc] init];
                alert.alertStyle = NSAlertStyleWarning;
                alert.messageText = @"检查更新失败";
                alert.informativeText = detail;
                [alert addButtonWithTitle:@"好的"];
                [alert addButtonWithTitle:@"打开发行页"];
                if ([alert runModal] == NSAlertSecondButtonReturn)
                    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:kReleasePageURL]];
                return;
            }

            NSError *jerr = nil;
            id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:&jerr];
            if (jerr || ![json isKindOfClass:[NSDictionary class]]) {
                [self showWarningTitle:@"检查更新失败" text:@"无法解析 GitHub Release 响应。"];
                return;
            }
            NSDictionary *rel = (NSDictionary *)json;
            NSString *tagName = [rel[@"tag_name"] isKindOfClass:[NSString class]] ? rel[@"tag_name"] : @"";
            NSString *htmlURL = [rel[@"html_url"] isKindOfClass:[NSString class]] ? rel[@"html_url"] : kReleasePageURL;
            NSString *body = [rel[@"body"] isKindOfClass:[NSString class]] ? rel[@"body"] : @"";
            NSArray *assets = [rel[@"assets"] isKindOfClass:[NSArray class]] ? rel[@"assets"] : @[];

            if (!tagName.length) {
                [self showWarningTitle:@"检查更新失败" text:@"未找到有效的版本标签。"];
                return;
            }

            NSString *zipURL = nil;
            NSString *assetName = nil;
            long long assetSize = 0;
            for (id item in assets) {
                if (![item isKindOfClass:[NSDictionary class]]) continue;
                NSDictionary *ad = (NSDictionary *)item;
                NSString *nm = [ad[@"name"] isKindOfClass:[NSString class]] ? ad[@"name"] : @"";
                NSString *dl = [ad[@"browser_download_url"] isKindOfClass:[NSString class]] ? ad[@"browser_download_url"] : @"";
                if (![[nm lowercaseString] hasSuffix:@".zip"] || !is_trusted_download_url(dl))
                    continue;
                if ([nm rangeOfString:@"LegionMuxMenu" options:NSCaseInsensitiveSearch].location != NSNotFound) {
                    zipURL = dl;
                    assetName = nm;
                    assetSize = [ad[@"size"] isKindOfClass:[NSNumber class]] ? [ad[@"size"] longLongValue] : 0;
                    break;
                }
                if (!zipURL) {
                    zipURL = dl;
                    assetName = nm;
                    assetSize = [ad[@"size"] isKindOfClass:[NSNumber class]] ? [ad[@"size"] longLongValue] : 0;
                }
            }

            if (compare_semver(curVer, tagName) == NSOrderedAscending) {
                NSString *notes = [body stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                if (notes.length > 500)
                    notes = [[notes substringToIndex:500] stringByAppendingString:@"…"];
                NSMutableString *info = [NSMutableString string];
                if (assetName.length) {
                    if (assetSize > 0)
                        [info appendFormat:@"发行包: %@ (%.2f MB)\n", assetName, (double)assetSize / (1024.0 * 1024.0)];
                    else
                        [info appendFormat:@"发行包: %@\n", assetName];
                }
                if (notes.length)
                    [info appendFormat:@"\n%@", notes];

                [NSApp activate];
                NSAlert *alert = [[NSAlert alloc] init];
                alert.alertStyle = NSAlertStyleInformational;
                alert.messageText = [NSString stringWithFormat:@"发现新版本 %@（当前 v%@）", tagName, curVer];
                alert.informativeText = info.length ? info : @"是否前往查看或下载更新？";
                if (zipURL.length) {
                    [alert addButtonWithTitle:@"下载并更新"];
                    [alert addButtonWithTitle:@"前往 GitHub"];
                    [alert addButtonWithTitle:@"稍后"];
                    NSModalResponse resp = [alert runModal];
                    if (resp == NSAlertFirstButtonReturn)
                        [self downloadAndInstallUpdateFromURL:zipURL version:tagName assetName:assetName ?: @"update.zip"];
                    else if (resp == NSAlertSecondButtonReturn)
                        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:htmlURL]];
                } else {
                    [alert addButtonWithTitle:@"前往 GitHub"];
                    [alert addButtonWithTitle:@"稍后"];
                    if ([alert runModal] == NSAlertFirstButtonReturn)
                        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:htmlURL]];
                }
            } else {
                [NSApp activate];
                NSAlert *alert = [[NSAlert alloc] init];
                alert.alertStyle = NSAlertStyleInformational;
                alert.messageText = [NSString stringWithFormat:@"当前已是最新版本 (v%@)", curVer];
                alert.informativeText = [NSString stringWithFormat:@"GitHub 最新发行版为 %@。", tagName];
                [alert addButtonWithTitle:@"好的"];
                [alert addButtonWithTitle:@"打开发行页"];
                if ([alert runModal] == NSAlertSecondButtonReturn)
                    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:htmlURL]];
            }
        });
    }];
    [task resume];
    [session finishTasksAndInvalidate];
}

- (void)downloadAndInstallUpdateFromURL:(NSString *)urlStr version:(NSString *)tag assetName:(NSString *)assetName
{
    if (!is_trusted_download_url(urlStr)) {
        [self showWarningTitle:@"更新地址不受信任" text:urlStr ?: @""];
        return;
    }
    [self setUpdateBusy:YES title:@"正在下载更新…"];
    append_log([NSString stringWithFormat:@"update download start: %@ (%@)", tag, assetName]);

    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = 60.0;
    cfg.timeoutIntervalForResource = 180.0;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:urlStr]];
    [req setValue:@"LegionMuxMenu/updater" forHTTPHeaderField:@"User-Agent"];

    NSURLSessionDownloadTask *task = [session downloadTaskWithRequest:req
                                                    completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
        NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
        if (error || !http || http.statusCode != 200 || !location) {
            NSString *detail = error ? (error.localizedDescription ?: @"下载失败")
                                     : [NSString stringWithFormat:@"下载返回 HTTP %ld", (long)(http ? http.statusCode : 0)];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self setUpdateBusy:NO title:@"检查更新…"];
                [self showWarningTitle:@"下载更新失败" text:detail];
            });
            return;
        }

        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *stage = [NSString stringWithFormat:@"/tmp/legion-mux-update-%d", getpid()];
        NSString *zipPath = [stage stringByAppendingPathComponent:@"archive.zip"];
        NSString *extractDir = [stage stringByAppendingPathComponent:@"extract"];
        [fm removeItemAtPath:stage error:nil];
        NSError *fsErr = nil;
        if (![fm createDirectoryAtPath:extractDir withIntermediateDirectories:YES attributes:nil error:&fsErr] ||
            ![fm moveItemAtURL:location toURL:[NSURL fileURLWithPath:zipPath] error:&fsErr]) {
            NSString *msg = fsErr.localizedDescription ?: @"写入临时目录失败";
            [fm removeItemAtPath:stage error:nil];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self setUpdateBusy:NO title:@"检查更新…"];
                [self showWarningTitle:@"准备更新失败" text:msg];
            });
            return;
        }

        NSString *dittoOut = nil;
        int rc = run_tool(@"/usr/bin/ditto", @[ @"-xk", zipPath, extractDir ], &dittoOut);
        if (rc != 0) {
            [fm removeItemAtPath:stage error:nil];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self setUpdateBusy:NO title:@"检查更新…"];
                [self showWarningTitle:@"解压更新包失败" text:dittoOut ?: @"ditto 解压失败"];
            });
            return;
        }

        NSString *newApp = nil;
        NSString *newCli = nil;
        NSArray<NSString *> *top = [fm contentsOfDirectoryAtPath:extractDir error:nil] ?: @[];
        for (NSString *entry in top) {
            NSString *full = [extractDir stringByAppendingPathComponent:entry];
            if ([entry isEqualToString:@"LegionMuxMenu.app"])
                newApp = full;
            else if ([entry isEqualToString:@"legion-mux"])
                newCli = full;
            else {
                BOOL isDir = NO;
                if ([fm fileExistsAtPath:full isDirectory:&isDir] && isDir) {
                    NSString *subApp = [full stringByAppendingPathComponent:@"LegionMuxMenu.app"];
                    if ([fm fileExistsAtPath:subApp] && !newApp)
                        newApp = subApp;
                    NSString *subCli = [full stringByAppendingPathComponent:@"legion-mux"];
                    if ([fm fileExistsAtPath:subCli] && !newCli)
                        newCli = subCli;
                }
            }
        }

        NSString *newBin = newApp ? [newApp stringByAppendingPathComponent:@"Contents/MacOS/LegionMuxMenu"] : nil;
        if (!newApp || ![fm fileExistsAtPath:newBin]) {
            [fm removeItemAtPath:stage error:nil];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self setUpdateBusy:NO title:@"检查更新…"];
                [self showWarningTitle:@"更新包无效" text:@"未在压缩包中找到 LegionMuxMenu.app。"];
            });
            return;
        }

        if (run_tool(@"/usr/bin/codesign", @[ @"-v", @"--strict", @"--deep", newApp ], NULL) != 0) {
            (void)run_tool(@"/usr/bin/codesign", @[ @"-f", @"-s", @"-", @"--deep", newApp ], NULL);
            if (run_tool(@"/usr/bin/codesign", @[ @"-v", @"--strict", @"--deep", newApp ], NULL) != 0) {
                [fm removeItemAtPath:stage error:nil];
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self setUpdateBusy:NO title:@"检查更新…"];
                    [self showWarningTitle:@"更新包签名校验失败" text:@"已取消安装，当前版本未受影响。"];
                });
                return;
            }
        }

        NSString *destApp = @"/Applications/LegionMuxMenu.app";
        NSString *oldApp = [stage stringByAppendingPathComponent:@"old.app"];
        BOOL movedOld = NO;
        if ([fm fileExistsAtPath:destApp]) {
            if (![fm moveItemAtPath:destApp toPath:oldApp error:&fsErr]) {
                NSString *msg = fsErr.localizedDescription ?: @"备份旧版本失败";
                [fm removeItemAtPath:stage error:nil];
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self setUpdateBusy:NO title:@"检查更新…"];
                    [self showWarningTitle:@"替换应用失败" text:msg];
                });
                return;
            }
            movedOld = YES;
        }
        if (![fm moveItemAtPath:newApp toPath:destApp error:&fsErr]) {
            NSString *msg = fsErr.localizedDescription ?: @"写入新版本失败";
            if (movedOld)
                [fm moveItemAtPath:oldApp toPath:destApp error:nil];
            [fm removeItemAtPath:stage error:nil];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self setUpdateBusy:NO title:@"检查更新…"];
                [self showWarningTitle:@"替换应用失败" text:msg];
            });
            return;
        }
        (void)run_tool(kLsRegisterPath, @[ @"-f", destApp ], NULL);

        BOOL cliUpdated = NO;
        if (newCli && [fm fileExistsAtPath:newCli]) {
            if (run_tool(kSudoPath, @[ @"-n", @"/usr/bin/install", @"-o", @"root", @"-g", @"wheel", @"-m", @"0755", newCli, kMuxCliPath ], NULL) == 0) {
                (void)run_tool(kSudoPath, @[ @"-n", @"/usr/bin/codesign", @"-f", @"-s", @"-", kMuxCliPath ], NULL);
                cliUpdated = YES;
            }
        }
        [fm removeItemAtPath:stage error:nil];
        append_log([NSString stringWithFormat:@"update installed %@ (cliUpdated=%d)", tag, (int)cliUpdated]);

        dispatch_async(dispatch_get_main_queue(), ^{
            [self setUpdateBusy:NO title:@"检查更新…"];
            [NSApp activate];
            NSAlert *done = [[NSAlert alloc] init];
            done.alertStyle = NSAlertStyleInformational;
            done.messageText = [NSString stringWithFormat:@"已更新至 %@", tag];
            done.informativeText = cliUpdated
                ? @"LegionMuxMenu.app 与 legion-mux 已更新，点击确定后自动重启。"
                : @"LegionMuxMenu.app 已更新（legion-mux 未自动替换，如需同步请运行包内 install.sh），点击确定后自动重启。";
            [done addButtonWithTitle:@"重启应用"];
            [done runModal];

            NSString *target = [NSString stringWithFormat:@"gui/%u/%@", getuid(), kLaunchAgentLabel];
            if (run_tool(@"/bin/launchctl", @[ @"kickstart", @"-k", target ], NULL) != 0) {
                NSWorkspaceOpenConfiguration *ocfg = [NSWorkspaceOpenConfiguration configuration];
                ocfg.createsNewApplicationInstance = YES;
                [[NSWorkspace sharedWorkspace] openApplicationAtURL:[NSURL fileURLWithPath:destApp]
                                                      configuration:ocfg
                                                  completionHandler:^(NSRunningApplication *app, NSError *err) {
                    (void)app; (void)err;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        [NSApp terminate:nil];
                    });
                }];
            }
        });
    }];
    [task resume];
    [session finishTasksAndInvalidate];
}

- (void)onToggleMux:(id)sender
{
    (void)sender;
    if (self.switching)
        return;
    self.switching = YES;
    [self refreshStatus];

    dispatch_async(self.switchQueue, ^{
        NSString *output = nil;
        int rc = [self runMuxSubcommand:@"toggle" output:&output];
        dispatch_async(dispatch_get_main_queue(), ^{
            self.switching = NO;
            [self refreshStatus];
            if (rc != 0) {
                NSAlert *alert = [[NSAlert alloc] init];
                alert.alertStyle = NSAlertStyleWarning;
                alert.messageText = @"显卡切换失败";
                alert.informativeText = [NSString stringWithFormat:@"退出码: %d\n%@", rc, output ?: @""];
                [alert runModal];
            }
        });
    });
}

- (void)handlePowerMessage:(natural_t)messageType argument:(void *)messageArgument
{
    switch (messageType) {
    case kIOMessageCanSystemSleep:
        IOAllowPowerChange(self.rootPort, (long)messageArgument);
        break;
    case kIOMessageSystemWillSleep: {
        BOOL autoRet = [[NSUserDefaults standardUserDefaults] boolForKey:kPrefAutoReturnKey];
        int mux = sysctl_int_or("debug.legionhybrid_mux_state", 0);
        if (autoRet && mux == 2) {
            append_log(@"pm: SystemWillSleep on RTX 5070 -> auto-switching to iGPU");
            dispatch_async(self.switchQueue, ^{
                NSString *output = nil;
                (void)[self runMuxSubcommand:@"to-igpu" output:&output];
                dispatch_async(dispatch_get_main_queue(), ^{
                    [self refreshStatus];
                    IOAllowPowerChange(self.rootPort, (long)messageArgument);
                });
            });
        } else {
            IOAllowPowerChange(self.rootPort, (long)messageArgument);
        }
        break;
    }
    case kIOMessageSystemHasPoweredOn: {
        append_log(@"pm: SystemHasPoweredOn");
        [self refreshStatus];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [self refreshStatus];
        });
        break;
    }
    default:
        break;
    }
}

@end

int main(int argc, const char *argv[])
{
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        AppDelegate *delegate = [[AppDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
