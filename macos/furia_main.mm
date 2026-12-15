// FURIA-LWP for macOS: native Cocoa + Metal desktop wallpaper host around the
// shared src/ simulation core.
//
// Desktop mode (default): one borderless NSWindow per display (or primary
// only, [macos] all_displays) at kCGDesktopWindowLevel + 1 (above macOS's
// static wallpaper, strictly below Desktop icons, Dock and app windows),
// menu bar NSStatusItem, native Settings window, Core Audio Process Tap for
// Mac audio reactivity, and automatic pause on fullscreen apps, covered
// desktop, screen sleep or lock.
//
// CLI switches:
//   --settings                    open Settings window at launch
//   --preview <file.points2>      preview a single model in a resizable window
//   --window                      run the backdrop in a normal resizable window
//   --shot <out.png> [--frames N] [--res auto|720|1080|1440|2160|2880] [--model <file.points2>]
//                                 render N frames offscreen to a PNG and exit
//   --help                        print usage and exit
#import <Cocoa/Cocoa.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <QuartzCore/CAMetalLayer.h>

#include "furia_audio.h"
#include "furia_renderer.h"
#include "furia_settings.h"
#include "furia_settings_window.h"
#include "fury_models.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// ---- Rectangle subtraction for exact desktop-covered detection --------------

namespace {

struct Rect2D {
    double x0, y0, x1, y1;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
};

std::vector<Rect2D> subtract_rect(const std::vector<Rect2D>& region, const Rect2D& cut)
{
    std::vector<Rect2D> out;
    out.reserve(region.size() + 4);
    for (const Rect2D& r : region) {
        if (cut.x1 <= r.x0 || cut.x0 >= r.x1 || cut.y1 <= r.y0 || cut.y0 >= r.y1) {
            out.push_back(r);
            continue;
        }
        const double ix0 = std::max(r.x0, cut.x0), ix1 = std::min(r.x1, cut.x1);
        const double iy0 = std::max(r.y0, cut.y0), iy1 = std::min(r.y1, cut.y1);
        if (iy0 > r.y0) out.push_back({ r.x0, r.y0, r.x1, iy0 });
        if (iy1 < r.y1) out.push_back({ r.x0, iy1, r.x1, r.y1 });
        if (ix0 > r.x0) out.push_back({ r.x0, iy0, ix0, iy1 });
        if (ix1 < r.x1) out.push_back({ ix1, iy0, r.x1, iy1 });
    }
    return out;
}

Rect2D nsrect_to_quartz(NSRect r, double main_h)
{
    const double qy0 = main_h - (r.origin.y + r.size.height);
    return { r.origin.x, qy0, r.origin.x + r.size.width, qy0 + r.size.height };
}

NSImage* make_menubar_icon()
{
    NSSize sz = NSMakeSize(18, 18);
    NSImage* img = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect) {
        [[NSColor blackColor] setStroke];
        [[NSColor blackColor] setFill];
        // Clean geometric double chevron suggestive of a sleek AG craft silhouette.
        NSBezierPath* outer = [NSBezierPath bezierPath];
        [outer moveToPoint:NSMakePoint(9.0, 15.5)];
        [outer lineToPoint:NSMakePoint(15.5, 3.5)];
        [outer lineToPoint:NSMakePoint(12.2, 3.5)];
        [outer lineToPoint:NSMakePoint(9.0, 9.8)];
        [outer lineToPoint:NSMakePoint(5.8, 3.5)];
        [outer lineToPoint:NSMakePoint(2.5, 3.5)];
        [outer closePath];
        [outer fill];

        NSBezierPath* dot = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(7.7, 2.8, 2.6, 2.6)];
        [dot fill];
        return YES;
    }];
    [img setTemplate:YES];
    return img;
}

bool macos_is_on_battery()
{
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return false;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    const bool battery = type && CFStringCompare(type, CFSTR(kIOPSBatteryPowerValue), 0) == kCFCompareEqualTo;
    CFRelease(info);
    return battery;
}

bool macos_is_low_power_mode()
{
    if (@available(macOS 12.0, *)) {
        return [NSProcessInfo processInfo].lowPowerModeEnabled;
    }
    return false;
}

NSString* const kOpenSettingsNotif = @"dev.furia.lwp.openSettings";

int acquire_instance_lock()
{
    const std::string p = macos_app_support_dir() + "/furia-lwp.lock";
    int fd = open(p.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void print_usage()
{
    fprintf(stderr,
            "FURIA-LWP for macOS — WipEout HD Fury animated desktop background\n"
            "Usage:\n"
            "  furia-lwp [options]\n"
            "Options:\n"
            "  --settings                 Open Settings window at launch\n"
            "  --window                   Show in a normal resizable window instead of desktop\n"
            "  --preview <file.points2>   Preview a single .points2 model in a window\n"
            "  --shot <out.png>           Render offscreen to a PNG and exit\n"
            "    --frames <N>             Frames to step before screenshot (default 90)\n"
            "    --res <auto|720|1080|1440|2160|2880>  Resolution override for --shot\n"
            "    --model <file.points2>   Single model override for --shot\n"
            "  --help                     Show this message\n");
}

}   // namespace

// ---- Metal-backed NSView ----------------------------------------------------

@interface FuriaMetalView : NSView
@property (nonatomic, assign) int slotId;
@property (nonatomic, assign) MacRenderer* renderer;
@property (nonatomic, assign) uint32_t backingWidth;
@property (nonatomic, assign) uint32_t backingHeight;
@property (nonatomic, readonly) CAMetalLayer* metalLayer;
- (void)syncDrawableSize;
@end

@implementation FuriaMetalView

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
    }
    return self;
}

- (CALayer*)makeBackingLayer {
    CAMetalLayer* l = [CAMetalLayer layer];
    l.pixelFormat = MTLPixelFormatBGRA8Unorm;
    l.framebufferOnly = YES;
    l.maximumDrawableCount = 2;
    l.displaySyncEnabled = NO;
    return l;
}

- (CAMetalLayer*)metalLayer {
    return (CAMetalLayer*)self.layer;
}

- (void)syncDrawableSize {
    CAMetalLayer* l = self.metalLayer;
    if (!l) return;
    CGFloat scale = self.window ? self.window.backingScaleFactor : [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;
    l.contentsScale = scale;
    CGSize pts = self.bounds.size;
    uint32_t pw = (uint32_t)std::max(1.0, floor(pts.width * scale + 0.5));
    uint32_t ph = (uint32_t)std::max(1.0, floor(pts.height * scale + 0.5));
    self.backingWidth = pw;
    self.backingHeight = ph;
    // Do NOT force full 5K Retina drawableSize here — MacRenderer sets the
    // optimal aspect-capped drawableSize (matching rendered 720p/1080p) so
    // QuartzCore/DCP performs the final display upscale in hardware for free!
    if (self.renderer) self.renderer->resize_surface(self.slotId, pw, ph);
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self syncDrawableSize];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self syncDrawableSize];
}

@end

// ---- Borderless desktop window (never nudged by AppKit screen constraints) --

@interface FuriaDesktopWindow : NSWindow
@end

@implementation FuriaDesktopWindow
- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen*)screen {
    (void)screen;
    return frameRect;
}
@end

// ---- Desktop window slot tracking -------------------------------------------

@interface FuriaDisplayWin : NSObject
@property (nonatomic, assign) int slotId;
@property (nonatomic, strong) NSWindow* window;
@property (nonatomic, strong) FuriaMetalView* view;
@property (nonatomic, strong) NSScreen* screen;
@end

@implementation FuriaDisplayWin
@end

// ---- App delegate -----------------------------------------------------------

@interface FuriaAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate> {
@public
    BOOL windowedMode_;
    BOOL openSettingsAtLaunch_;
    std::wstring previewFile_;
    int lockFd_;

    MacSettings settings_;
    std::unique_ptr<MacRenderer> renderer_;
    int nextSlotId_;
    BOOL screenAsleep_;
    BOOL screenLocked_;
    BOOL sessionInactive_;
}
@property (nonatomic, strong) NSMutableArray<FuriaDisplayWin*>* displayWins;
@property (nonatomic, strong) NSStatusItem* statusItem;
@property (nonatomic, strong) NSMenuItem* miPauseFs;
@property (nonatomic, strong) NSMenuItem* miPauseCov;
@property (nonatomic, strong) NSMenuItem* miPauseLowPower;
@property (nonatomic, strong) NSMenuItem* miMusicMenu;
@property (nonatomic, strong) NSMenuItem* miMusicMac;
@property (nonatomic, strong) NSMenuItem* miMusicNone;
@property (nonatomic, strong) NSMenuItem* miOpenAtLogin;
@property (nonatomic, strong) NSMenuItem* miResAuto;
@property (nonatomic, strong) NSMenuItem* miRes720;
@property (nonatomic, strong) NSMenuItem* miRes1080;
@property (nonatomic, strong) NSMenuItem* miRes1440;
@property (nonatomic, strong) NSMenuItem* miRes2160;
@property (nonatomic, strong) NSMenuItem* miRes2880;
@property (nonatomic, strong) NSMenuItem* miPerfFull;
@property (nonatomic, strong) NSMenuItem* miPerfBalanced;
@property (nonatomic, strong) NSMenuItem* miPerfMinimal;
@property (nonatomic, strong) NSTimer* pollTimer;
@property (nonatomic, strong) NSTask* previewTask;
@end

@implementation FuriaAppDelegate

- (instancetype)init {
    if ((self = [super init])) {
        lockFd_ = -1;
        nextSlotId_ = 1;
        _displayWins = [NSMutableArray array];
    }
    return self;
}

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    (void)note;
    const bool hadSettings = macos_settings_load(macos_settings_path(), settings_);

    renderer_.reset(new MacRenderer);
    if (!previewFile_.empty()) renderer_->set_preview_file(previewFile_);
    renderer_->set_status_callback([](const std::string& st) { macos_settings_set_status(st); });

    const BOOL isDesktop = !windowedMode_ && previewFile_.empty();
    std::vector<MacSurfaceSpec> specs;
    if (isDesktop) {
        [self createDesktopWindows:&specs];
    } else {
        [self createRegularWindow:&specs];
    }

    std::string err;
    if (!renderer_->start(settings_, specs, err)) {
        NSAlert* alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = @"FURIA-LWP could not start";
        alert.informativeText = [NSString stringWithUTF8String:err.c_str()];
        [alert runModal];
        [NSApp terminate:nil];
        return;
    }

    // Resolve default music choice now that renderer knows whether fury_menu_eq.bin loaded.
    const MacRendererInfo ri = renderer_->info();
    if (settings_.music < 0 || (settings_.music == kMacMusicMenu && !ri.has_theme))
        settings_.music = ri.has_theme ? kMacMusicMenu : kMacMusicNone;

    // On first launch on older Intel integrated GPUs, default to Balanced for smoother/cooler running.
    if (!hadSettings && isDesktop && ri.gpu_tier == kMacGpuLow) {
        macos_apply_perf_preset(settings_, kMacPerfBalanced);
        renderer_->apply_settings(settings_, false);
    }

    if (isDesktop) {
        [self setupMenuBar];
        [self registerNotifications];
        [self updateSystemPaused];
        self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                          target:self
                                                        selector:@selector(onPollTimer:)
                                                        userInfo:nil
                                                         repeats:YES];
        if (openSettingsAtLaunch_ || ri.no_models) [self openSettingsWindow];
    } else {
        [NSApp activateIgnoringOtherApps:YES];
    }
}

- (void)applicationWillTerminate:(NSNotification*)note {
    (void)note;
    [self.pollTimer invalidate];
    self.pollTimer = nil;
    if (self.previewTask && self.previewTask.isRunning) [self.previewTask terminate];
    macos_settings_close();
    if (renderer_) {
        renderer_->stop();
        renderer_.reset();
    }
    for (FuriaDisplayWin* dw in self.displayWins) [dw.window close];
    [self.displayWins removeAllObjects];
    if (lockFd_ >= 0) {
        flock(lockFd_, LOCK_UN);
        close(lockFd_);
        lockFd_ = -1;
    }
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)app {
    (void)app;
    return windowedMode_ || !previewFile_.empty();
}

// ---- Windows creation -------------------------------------------------------

- (void)createDesktopWindows:(std::vector<MacSurfaceSpec>*)specsOut {
    for (FuriaDisplayWin* dw in self.displayWins) {
        dw.view.renderer = nullptr;
        [dw.window close];
    }
    [self.displayWins removeAllObjects];

    NSArray<NSScreen*>* screens = [NSScreen screens];
    if (screens.count == 0) return;
    if (!settings_.all_displays) screens = @[ screens[0] ];

    // Place right above macOS's static wallpaper and strictly below Desktop icons & Dock.
    const NSWindowLevel deskLevel = (NSWindowLevel)(CGWindowLevelForKey(kCGDesktopWindowLevelKey) + 1);

    for (NSScreen* scr in screens) {
        NSRect frame = scr.frame;
        FuriaDesktopWindow* win = [[FuriaDesktopWindow alloc] initWithContentRect:frame
                                                                        styleMask:NSWindowStyleMaskBorderless
                                                                          backing:NSBackingStoreBuffered
                                                                            defer:NO];
        win.level = deskLevel;
        win.collectionBehavior = (NSWindowCollectionBehaviorCanJoinAllSpaces |
                                  NSWindowCollectionBehaviorStationary |
                                  NSWindowCollectionBehaviorIgnoresCycle);
        win.ignoresMouseEvents = YES;
        win.hasShadow = NO;
        win.opaque = YES;
        win.backgroundColor = [NSColor blackColor];
        win.releasedWhenClosed = NO;

        FuriaMetalView* view = [[FuriaMetalView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        view.slotId = nextSlotId_++;
        view.renderer = renderer_.get();
        win.contentView = view;
        [win setFrame:frame display:YES];
        [win orderBack:nil];
        [view syncDrawableSize];

        FuriaDisplayWin* dw = [[FuriaDisplayWin alloc] init];
        dw.slotId = view.slotId;
        dw.window = win;
        dw.view = view;
        dw.screen = scr;
        [self.displayWins addObject:dw];

        if (specsOut) {
            MacSurfaceSpec sp;
            sp.id = view.slotId;
            sp.layer = view.metalLayer;
            sp.width = view.backingWidth;
            sp.height = view.backingHeight;
            sp.letterbox = false;
            specsOut->push_back(sp);
        }
    }
}

- (void)createRegularWindow:(std::vector<MacSurfaceSpec>*)specsOut {
    NSRect frame = NSMakeRect(0, 0, 1280, 720);
    NSWindow* win = [[NSWindow alloc] initWithContentRect:frame
                                                styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                           NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    if (!previewFile_.empty()) {
        std::string u = fury_utf8(previewFile_);
        const size_t sl = u.find_last_of('/');
        if (sl != std::string::npos) u = u.substr(sl + 1);
        win.title = [NSString stringWithFormat:@"FURIA-LWP Preview — %s", u.c_str()];
    } else {
        win.title = @"FURIA-LWP";
    }
    win.backgroundColor = [NSColor blackColor];
    win.delegate = self;
    [win center];

    FuriaMetalView* view = [[FuriaMetalView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    view.slotId = nextSlotId_++;
    view.renderer = renderer_.get();
    win.contentView = view;
    [win makeKeyAndOrderFront:nil];
    [view syncDrawableSize];

    FuriaDisplayWin* dw = [[FuriaDisplayWin alloc] init];
    dw.slotId = view.slotId;
    dw.window = win;
    dw.view = view;
    dw.screen = win.screen;
    [self.displayWins addObject:dw];

    if (specsOut) {
        MacSurfaceSpec sp;
        sp.id = view.slotId;
        sp.layer = view.metalLayer;
        sp.width = view.backingWidth;
        sp.height = view.backingHeight;
        sp.letterbox = true;
        specsOut->push_back(sp);
    }
}

// ---- Menu bar ---------------------------------------------------------------

- (void)setupMenuBar {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.image = make_menubar_icon();
    self.statusItem.button.toolTip = @"FURIA-LWP";

    NSMenu* menu = [[NSMenu alloc] initWithTitle:@"FURIA-LWP"];

    self.miPauseFs = [[NSMenuItem alloc] initWithTitle:@"Pause when an app is fullscreen"
                                                action:@selector(onTogglePauseFs:)
                                         keyEquivalent:@""];
    self.miPauseFs.target = self;
    [menu addItem:self.miPauseFs];

    self.miPauseCov = [[NSMenuItem alloc] initWithTitle:@"Pause when the desktop is covered"
                                                 action:@selector(onTogglePauseCov:)
                                          keyEquivalent:@""];
    self.miPauseCov.target = self;
    [menu addItem:self.miPauseCov];

    self.miPauseLowPower = [[NSMenuItem alloc] initWithTitle:@"Pause in Low Power Mode"
                                                      action:@selector(onTogglePauseLowPower:)
                                               keyEquivalent:@""];
    self.miPauseLowPower.target = self;
    [menu addItem:self.miPauseLowPower];

    [menu addItem:[NSMenuItem separatorItem]];

    self.miMusicMenu = [[NSMenuItem alloc] initWithTitle:@"Music: menu theme (recorded)"
                                                  action:@selector(onSelectMusicMenu:)
                                           keyEquivalent:@""];
    self.miMusicMenu.target = self;
    [menu addItem:self.miMusicMenu];

    self.miMusicMac = [[NSMenuItem alloc] initWithTitle:@"Music: Mac audio"
                                                 action:@selector(onSelectMusicMac:)
                                          keyEquivalent:@""];
    self.miMusicMac.target = self;
    [menu addItem:self.miMusicMac];

    self.miMusicNone = [[NSMenuItem alloc] initWithTitle:@"Music: none (pinned)"
                                                  action:@selector(onSelectMusicNone:)
                                           keyEquivalent:@""];
    self.miMusicNone.target = self;
    [menu addItem:self.miMusicNone];

    [menu addItem:[NSMenuItem separatorItem]];

    self.miOpenAtLogin = [[NSMenuItem alloc] initWithTitle:@"Open at login"
                                                    action:@selector(onToggleOpenAtLogin:)
                                             keyEquivalent:@""];
    self.miOpenAtLogin.target = self;
    [menu addItem:self.miOpenAtLogin];

    NSMenuItem* miRes = [[NSMenuItem alloc] initWithTitle:@"Resolution" action:nil keyEquivalent:@""];
    NSMenu* resMenu = [[NSMenu alloc] initWithTitle:@"Resolution"];
    resMenu.autoenablesItems = NO;
    auto makeResItem = ^(NSString* title, NSInteger tag) {
        NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title action:@selector(onSelectResolution:) keyEquivalent:@""];
        mi.target = self;
        mi.tag = tag;
        return mi;
    };
    self.miResAuto = makeResItem(@"Auto (Match display)", 0);
    self.miRes720 = makeResItem(@"720p (1280×720, 2× MSAA)", 720);
    self.miRes1080 = makeResItem(@"1080p (1920×1080)", 1080);
    self.miRes1440 = makeResItem(@"1440p (2560×1440)", 1440);
    self.miRes2160 = makeResItem(@"4K (3840×2160)", 2160);
    self.miRes2880 = makeResItem(@"5K (5120×2880)", 2880);
    [resMenu addItem:self.miResAuto];
    [resMenu addItem:[NSMenuItem separatorItem]];
    [resMenu addItem:self.miRes720];
    [resMenu addItem:self.miRes1080];
    [resMenu addItem:self.miRes1440];
    [resMenu addItem:self.miRes2160];
    [resMenu addItem:self.miRes2880];
    miRes.submenu = resMenu;
    [menu addItem:miRes];

    NSMenuItem* miPerf = [[NSMenuItem alloc] initWithTitle:@"Performance" action:nil keyEquivalent:@""];
    NSMenu* perfMenu = [[NSMenu alloc] initWithTitle:@"Performance"];
    self.miPerfFull = [[NSMenuItem alloc] initWithTitle:@"Full (1:1 game)" action:@selector(onSelectPerfFull:) keyEquivalent:@""];
    self.miPerfFull.target = self;
    self.miPerfBalanced = [[NSMenuItem alloc] initWithTitle:@"Balanced (lighter GPU)" action:@selector(onSelectPerfBalanced:) keyEquivalent:@""];
    self.miPerfBalanced.target = self;
    self.miPerfMinimal = [[NSMenuItem alloc] initWithTitle:@"Minimal (lowest GPU)" action:@selector(onSelectPerfMinimal:) keyEquivalent:@""];
    self.miPerfMinimal.target = self;
    [perfMenu addItem:self.miPerfFull];
    [perfMenu addItem:self.miPerfBalanced];
    [perfMenu addItem:self.miPerfMinimal];
    miPerf.submenu = perfMenu;
    [menu addItem:miPerf];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem* miSettings = [[NSMenuItem alloc] initWithTitle:@"Settings..."
                                                        action:@selector(onMenuSettings:)
                                                 keyEquivalent:@","];
    miSettings.target = self;
    [menu addItem:miSettings];

    NSMenuItem* miQuit = [[NSMenuItem alloc] initWithTitle:@"Quit FURIA-LWP"
                                                    action:@selector(onMenuQuit:)
                                             keyEquivalent:@"q"];
    miQuit.target = self;
    [menu addItem:miQuit];

    self.statusItem.menu = menu;
    [self syncMenuCheckmarks];
}

- (void)syncMenuCheckmarks {
    const MacRendererInfo ri = renderer_->info();
    self.miPauseFs.state = settings_.pause_fullscreen ? NSControlStateValueOn : NSControlStateValueOff;
    self.miPauseCov.state = settings_.pause_covered ? NSControlStateValueOn : NSControlStateValueOff;
    BOOL hasLowPowerAPI = NO;
    if (@available(macOS 12.0, *)) hasLowPowerAPI = YES;
    self.miPauseLowPower.enabled = hasLowPowerAPI;
    self.miPauseLowPower.state = settings_.pause_low_power ? NSControlStateValueOn : NSControlStateValueOff;
    self.miMusicMenu.enabled = ri.has_theme;
    self.miMusicMenu.state = (settings_.music == kMacMusicMenu) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miMusicMac.enabled = MacAudioCapture::supported();
    self.miMusicMac.state = (settings_.music == kMacMusicPc) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miMusicNone.state = (settings_.music == kMacMusicNone) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miOpenAtLogin.state = macos_login_item_enabled() ? NSControlStateValueOn : NSControlStateValueOff;
    if (ri.auto_w > 0 && ri.auto_h > 0) {
        self.miResAuto.title = [NSString stringWithFormat:@"Auto (Match display — %ux%u)", ri.auto_w, ri.auto_h];
    }
    self.miResAuto.state = (settings_.res <= 0) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miRes720.state = (settings_.res == 720) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miRes1080.enabled = ri.has_1080;
    self.miRes1080.state = (settings_.res == 1080) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miRes1440.enabled = ri.has_1080;
    self.miRes1440.state = (settings_.res == 1440) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miRes2160.enabled = ri.has_1080;
    self.miRes2160.state = (settings_.res == 2160) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miRes2880.enabled = ri.has_1080;
    self.miRes2880.state = (settings_.res == 2880) ? NSControlStateValueOn : NSControlStateValueOff;
    const MacPerfPreset preset = macos_detect_perf_preset(settings_);
    self.miPerfFull.state = (preset == kMacPerfFull) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miPerfBalanced.state = (preset == kMacPerfBalanced) ? NSControlStateValueOn : NSControlStateValueOff;
    self.miPerfMinimal.state = (preset == kMacPerfMinimal) ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)commitSettings:(const MacSettings&)next reloadModels:(BOOL)reload {
    const BOOL displaysChanged = (next.all_displays != settings_.all_displays);
    settings_ = next;
    macos_settings_save(macos_settings_path(), settings_);
    if (displaysChanged && !windowedMode_ && previewFile_.empty()) {
        std::vector<MacSurfaceSpec> specs;
        [self createDesktopWindows:&specs];
        renderer_->set_surfaces(specs);
    }
    renderer_->apply_settings(settings_, reload);
    [self updateSystemPaused];
    [self syncMenuCheckmarks];
}

- (void)onTogglePauseFs:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.pause_fullscreen = !next.pause_fullscreen;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onTogglePauseCov:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.pause_covered = !next.pause_covered;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onTogglePauseLowPower:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.pause_low_power = !next.pause_low_power;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onToggleOpenAtLogin:(id)sender {
    (void)sender;
    macos_set_login_item(!macos_login_item_enabled());
    [self syncMenuCheckmarks];
    macos_settings_refresh_from_host();
}

- (void)onSelectResolution:(NSMenuItem*)sender {
    MacSettings next = settings_;
    next.res = (int)sender.tag;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectPerfFull:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    macos_apply_perf_preset(next, kMacPerfFull);
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectPerfBalanced:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    macos_apply_perf_preset(next, kMacPerfBalanced);
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectPerfMinimal:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    macos_apply_perf_preset(next, kMacPerfMinimal);
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectMusicMenu:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.music = kMacMusicMenu;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectMusicMac:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.music = kMacMusicPc;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)onSelectMusicNone:(id)sender {
    (void)sender;
    MacSettings next = settings_;
    next.music = kMacMusicNone;
    [self commitSettings:next reloadModels:NO];
    macos_settings_refresh_from_host();
}

- (void)openSettingsWindow {
    MacSettingsCallbacks cbs;
    cbs.current_settings = [self]() { return settings_; };
    cbs.renderer_info = [self]() { return renderer_->info(); };
    cbs.apply = [self](const MacSettings& s, bool reload) {
        [self commitSettings:s reloadModels:reload];
    };
    cbs.preview_model = [self](const std::wstring& path) {
        if (self.previewTask && self.previewTask.isRunning) [self.previewTask terminate];
        NSTask* task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:macos_exe_path().c_str()]];
        task.arguments = @[ @"--preview", [NSString stringWithUTF8String:fury_utf8(path).c_str()] ];
        NSError* launchErr = nil;
        if ([task launchAndReturnError:&launchErr]) self.previewTask = task;
    };
    macos_settings_open(cbs);
}

- (void)onMenuSettings:(id)sender {
    (void)sender;
    [self openSettingsWindow];
}

- (void)onMenuQuit:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

// ---- System notifications & pause polling -----------------------------------

- (void)updateSystemPaused {
    const bool lowPowerPause = settings_.pause_low_power && macos_is_low_power_mode();
    const bool batteryPause = settings_.pause_on_battery && macos_is_on_battery();
    renderer_->set_system_paused(screenAsleep_ || screenLocked_ || sessionInactive_ || lowPowerPause || batteryPause);
}

- (void)registerNotifications {
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    [nc addObserver:self
           selector:@selector(onScreensChanged:)
               name:NSApplicationDidChangeScreenParametersNotification
             object:nil];
    if (@available(macOS 12.0, *)) {
        [nc addObserver:self
               selector:@selector(onPowerStateChanged:)
                   name:NSProcessInfoPowerStateDidChangeNotification
                 object:nil];
    }

    NSNotificationCenter* ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionActive:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];

    NSDistributedNotificationCenter* dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc addObserver:self selector:@selector(onScreenLocked:) name:@"com.apple.screenIsLocked" object:nil];
    [dnc addObserver:self selector:@selector(onScreenUnlocked:) name:@"com.apple.screenIsUnlocked" object:nil];
    [dnc addObserver:self selector:@selector(onExternalOpenSettings:) name:kOpenSettingsNotif object:nil];
}

- (void)onScreensChanged:(NSNotification*)note {
    (void)note;
    if (windowedMode_ || !previewFile_.empty()) return;
    std::vector<MacSurfaceSpec> specs;
    [self createDesktopWindows:&specs];
    renderer_->set_surfaces(specs);
    [self syncMenuCheckmarks];
    macos_settings_refresh_from_host();
}

- (void)onPowerStateChanged:(NSNotification*)note { (void)note; [self updateSystemPaused]; }
- (void)onScreenSleep:(NSNotification*)note { (void)note; screenAsleep_ = YES; [self updateSystemPaused]; }
- (void)onScreenWake:(NSNotification*)note { (void)note; screenAsleep_ = NO; [self updateSystemPaused]; }
- (void)onSessionResign:(NSNotification*)note { (void)note; sessionInactive_ = YES; [self updateSystemPaused]; }
- (void)onSessionActive:(NSNotification*)note { (void)note; sessionInactive_ = NO; [self updateSystemPaused]; }
- (void)onScreenLocked:(NSNotification*)note { (void)note; screenLocked_ = YES; [self updateSystemPaused]; }
- (void)onScreenUnlocked:(NSNotification*)note { (void)note; screenLocked_ = NO; [self updateSystemPaused]; }
- (void)onExternalOpenSettings:(NSNotification*)note { (void)note; [self openSettingsWindow]; }

- (void)onPollTimer:(NSTimer*)timer {
    (void)timer;
    if (!renderer_) return;
    if (settings_.pause_on_battery || settings_.pause_low_power) [self updateSystemPaused];
    if (!settings_.pause_fullscreen && !settings_.pause_covered) return;

    const pid_t myPid = getpid();
    const double mainH = CGDisplayBounds(CGMainDisplayID()).size.height;

    CFArrayRef arr = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly |
                                                    kCGWindowListExcludeDesktopElements,
                                                kCGNullWindowID);
    if (!arr) return;

    std::vector<Rect2D> opaqueWins;
    std::vector<Rect2D> allNormalWins;
    const CFIndex cnt = CFArrayGetCount(arr);
    opaqueWins.reserve((size_t)cnt);
    allNormalWins.reserve((size_t)cnt);

    for (CFIndex i = 0; i < cnt; i++) {
        NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(arr, i);
        NSNumber* layerNum = info[(__bridge NSString*)kCGWindowLayer];
        if (!layerNum || layerNum.intValue != 0) continue;   // normal app windows only
        NSNumber* pidNum = info[(__bridge NSString*)kCGWindowOwnerPID];
        if (pidNum && pidNum.intValue == myPid) continue;
        NSNumber* alphaNum = info[(__bridge NSString*)kCGWindowAlpha];
        const double alpha = alphaNum ? alphaNum.doubleValue : 1.0;
        if (alpha <= 0.01) continue;
        NSDictionary* bdict = info[(__bridge NSString*)kCGWindowBounds];
        CGRect cb{};
        if (!bdict || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bdict, &cb)) continue;
        if (cb.size.width < 16.0 || cb.size.height < 16.0) continue;
        const Rect2D r = { cb.origin.x, cb.origin.y, cb.origin.x + cb.size.width, cb.origin.y + cb.size.height };
        allNormalWins.push_back(r);
        if (alpha >= 0.98) opaqueWins.push_back(r);
    }
    CFRelease(arr);

    // Fullscreen detection: any normal window covering a display's full bounds (including menu bar).
    bool anyFs = false;
    if (settings_.pause_fullscreen) {
        for (NSScreen* scr in [NSScreen screens]) {
            const Rect2D sr = nsrect_to_quartz(scr.frame, mainH);
            for (const Rect2D& w : allNormalWins) {
                if (w.x0 <= sr.x0 + 2.0 && w.y0 <= sr.y0 + 2.0 &&
                    w.x1 >= sr.x1 - 2.0 && w.y1 >= sr.y1 - 2.0) {
                    anyFs = true;
                    break;
                }
            }
            if (anyFs) break;
        }
    }
    renderer_->set_fullscreen_active(anyFs);

    // Desktop-covered detection: exact 2D subtraction over each wallpaper display's visible desktop area.
    if (settings_.pause_covered) {
        for (FuriaDisplayWin* dw in self.displayWins) {
            NSScreen* scr = dw.screen ?: [NSScreen mainScreen];
            const Rect2D vis = nsrect_to_quartz(scr.visibleFrame, mainH);
            std::vector<Rect2D> rem = { vis };
            for (const Rect2D& w : opaqueWins) {
                rem = subtract_rect(rem, w);
                if (rem.empty()) break;
            }
            renderer_->set_surface_covered(dw.slotId, rem.empty());
        }
    }
}

@end

// ---- Entry point ------------------------------------------------------------

int main(int argc, char* argv[])
{
    @autoreleasepool {
        BOOL windowed = NO;
        BOOL openSettings = NO;
        std::wstring previewFile;
        std::string shotPath;
        int shotFrames = 90;
        int shotRes = -1;
        std::wstring shotModel;

        for (int i = 1; i < argc; i++) {
            const char* a = argv[i];
            if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
                print_usage();
                return 0;
            } else if (!strcmp(a, "--window")) {
                windowed = YES;
            } else if (!strcmp(a, "--settings")) {
                openSettings = YES;
            } else if (!strcmp(a, "--preview") && i + 1 < argc) {
                previewFile = fury_wide(argv[++i]);
            } else if (!strcmp(a, "--shot") && i + 1 < argc) {
                shotPath = argv[++i];
            } else if (!strcmp(a, "--frames") && i + 1 < argc) {
                shotFrames = atoi(argv[++i]);
            } else if (!strcmp(a, "--res") && i + 1 < argc) {
                const char* rv = argv[++i];
                if (!strcasecmp(rv, "auto") || !strcasecmp(rv, "native")) shotRes = 0;
                else if (!strcasecmp(rv, "4k")) shotRes = 2160;
                else if (!strcasecmp(rv, "5k")) shotRes = 2880;
                else shotRes = atoi(rv);
            } else if (!strcmp(a, "--model") && i + 1 < argc) {
                shotModel = fury_wide(argv[++i]);
            }
        }

        // Headless screenshot mode (no NSApplication window loop needed).
        if (!shotPath.empty()) {
            MacSettings s;
            macos_settings_load(macos_settings_path(), s);
            if (shotRes >= 0) s.res = shotRes;
            std::string err;
            if (!MacRenderer::render_screenshot(s, shotModel, shotPath, shotFrames, err)) {
                fprintf(stderr, "furia-lwp --shot failed: %s\n", err.c_str());
                return 1;
            }
            fprintf(stderr, "furia-lwp: wrote %s (%d frames, %s)\n", shotPath.c_str(), shotFrames,
                    s.res <= 0 ? "auto" : (std::to_string(s.res) + "p").c_str());
            return 0;
        }

        // Single-instance check for desktop mode.
        const BOOL isDesktop = !windowed && previewFile.empty();
        int lockFd = -1;
        if (isDesktop) {
            lockFd = acquire_instance_lock();
            if (lockFd < 0) {
                [[NSDistributedNotificationCenter defaultCenter] postNotificationName:kOpenSettingsNotif
                                                                               object:nil
                                                                             userInfo:nil
                                                                   deliverImmediately:YES];
                return 0;
            }
        }

        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:isDesktop ? NSApplicationActivationPolicyAccessory
                                           : NSApplicationActivationPolicyRegular];

        FuriaAppDelegate* del = [[FuriaAppDelegate alloc] init];
        del->windowedMode_ = windowed;
        del->openSettingsAtLaunch_ = openSettings;
        del->previewFile_ = previewFile;
        del->lockFd_ = lockFd;
        app.delegate = del;
        [app run];
        return 0;
    }
}
