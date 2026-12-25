// Copyright 2026 KSLengYu
// SPDX-License-Identifier: Apache-2.0

#import <Cocoa/Cocoa.h>
#import <IOKit/IOMessage.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <sys/sysctl.h>

static NSString *const kPrefAutoReturnKey = @"AutoReturnIgpuBeforeSleep";
static NSString *const kMuxCliPath = @"/usr/local/bin/legion-mux";
static NSString *const kSudoPath = @"/usr/bin/sudo";

static int sysctl_int_or(const char *name, int fallback)
{
    int val = fallback;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, NULL, 0) != 0 || len != sizeof(val))
        return fallback;
    return val;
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

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSMenuItem *ownerItem;
@property (nonatomic, strong) NSMenuItem *powerItem;
@property (nonatomic, strong) NSMenuItem *igpuItem;
@property (nonatomic, strong) NSMenuItem *switchItem;
@property (nonatomic, strong) NSMenuItem *autoReturnItem;
@property (nonatomic, strong) NSTimer *pollTimer;
@property (nonatomic, strong) dispatch_queue_t switchQueue;
@property (nonatomic, assign) BOOL switching;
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

- (void)applicationDidFinishLaunching:(NSNotification *)notification
{
    (void)notification;
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{ kPrefAutoReturnKey : @YES }];
    self.switchQueue = dispatch_queue_create("com.kslengyu.legionmux.switch", DISPATCH_QUEUE_SERIAL);

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    if (btn) {
        if (@available(macOS 11.0, *)) {
            NSImage *img = [NSImage imageWithSystemSymbolName:@"display" accessibilityDescription:@"MUX"];
            if (img) {
                img.template = YES;
                btn.image = img;
                btn.imagePosition = NSImageLeading;
            }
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

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"退出 LegionMux" action:@selector(terminate:) keyEquivalent:@"q"];
    quitItem.target = NSApp;
    [menu addItem:quitItem];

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

    [self refreshStatus];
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
    int mux = sysctl_int_or("debug.legionhybrid_mux_state", 0);
    int rtd3 = sysctl_int_or("debug.legionhybrid_rtd3_state", -1);
    int bl = sysctl_int_or("debug.xeintelfb_brightness", -1);
    int hz100 = sysctl_int_or("debug.xeintelfb_hw_hz", 0);

    NSStatusBarButton *btn = self.statusItem.button;
    if (btn) {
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
        int hz = (hz100 > 0) ? (hz100 + 50) / 100 : 0;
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
    [self refreshStatus];
}

- (void)onToggleAutoReturn:(id)sender
{
    (void)sender;
    BOOL next = ![[NSUserDefaults standardUserDefaults] boolForKey:kPrefAutoReturnKey];
    [[NSUserDefaults standardUserDefaults] setBool:next forKey:kPrefAutoReturnKey];
    self.autoReturnItem.state = next ? NSControlStateValueOn : NSControlStateValueOff;
    append_log([NSString stringWithFormat:@"auto-return before sleep = %d", (int)next]);
}

- (int)runMuxSubcommand:(NSString *)subcmd output:(NSString **)outText
{
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:kSudoPath];
    task.arguments = @[ @"-n", kMuxCliPath, subcmd ];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = pipe;

    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        NSString *msg = [NSString stringWithFormat:@"launch failed: %@", err.localizedDescription ?: @"unknown"];
        if (outText) *outText = msg;
        append_log([NSString stringWithFormat:@"cmd %@ -> %@", subcmd, msg]);
        return -1;
    }
    NSData *data = [[pipe fileHandleForReading] readDataToEndOfFile];
    [task waitUntilExit];
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    text = [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (outText) *outText = text;
    int status = task.terminationStatus;
    append_log([NSString stringWithFormat:@"cmd %@ -> rc=%d output=%@", subcmd, status, text.length ? text : @"(empty)"]);
    return status;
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
