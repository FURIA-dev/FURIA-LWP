#import "furia_settings_window.h"

#import <Cocoa/Cocoa.h>

#include "furia_audio.h"
#include "fury_models.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace {

// Exact same slider step tables as Windows (src/settings_window.cpp).
const int kHoldSteps[] = { 0, 5, 10, 15, 20, 30, 45, 60, 90, 120, 180, 240, 300, 420, 600 };
const int kNumHold = (int)(sizeof kHoldSteps / sizeof kHoldSteps[0]);

const int kWaitSteps[] = { 0, 10, 15, 20, 30, 45, 60, 90, 120, 180, 300, 600 };
const int kNumWait = (int)(sizeof kWaitSteps / sizeof kWaitSteps[0]);

int nearest_step(const int* steps, int n, float sec)
{
    int best = 0;
    for (int i = 1; i < n; i++)
        if (fabsf((float)steps[i] - sec) < fabsf((float)steps[best] - sec)) best = i;
    return best;
}

NSString* format_seconds(int sec)
{
    if (sec <= 0) return @"game";
    if (sec < 60) return [NSString stringWithFormat:@"%d s", sec];
    if (sec % 60 == 0) return [NSString stringWithFormat:@"%d min", sec / 60];
    return [NSString stringWithFormat:@"%d min %d s", sec / 60, sec % 60];
}

// Same sRGB conversion as Windows (settings_window.cpp swatch_rgb).
NSColor* linear_to_swatch_color(const float c[3])
{
    const float m = std::max(c[0], std::max(c[1], c[2]));
    CGFloat out[3] = { 0.0, 0.0, 0.0 };
    for (int k = 0; k < 3 && m > 0.0f; k++) {
        const double x = (double)c[k] / m;
        const double e = x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
        out[k] = std::clamp(e, 0.0, 1.0);
    }
    return [NSColor colorWithSRGBRed:out[0] green:out[1] blue:out[2] alpha:1.0];
}

bool srgb_nscolor_to_hs(NSColor* col, float& out_h, float& out_s)
{
    NSColor* srgb = [col colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!srgb) return false;
    CGFloat r = 0, g = 0, b = 0, a = 1;
    [srgb getRed:&r green:&g blue:&b alpha:&a];
    float lin[3];
    const double v[3] = { (double)r, (double)g, (double)b };
    for (int k = 0; k < 3; k++)
        lin[k] = (float)(v[k] <= 0.04045 ? v[k] / 12.92 : pow((v[k] + 0.055) / 1.055, 2.4));
    double h = 0, s = 0, val = 0;
    fury_rgb_hsv(lin, h, s, val);
    if (val <= 0.0) return false;
    out_h = (float)h;
    out_s = (float)s;
    return true;
}

NSTextField* make_label(NSString* text, NSRect frame, BOOL secondary)
{
    NSTextField* tf = [[NSTextField alloc] initWithFrame:frame];
    tf.stringValue = text;
    tf.bezeled = NO;
    tf.drawsBackground = NO;
    tf.editable = NO;
    tf.selectable = NO;
    tf.font = secondary ? [NSFont systemFontOfSize:10.5] : [NSFont systemFontOfSize:12.0];
    tf.textColor = secondary ? [NSColor secondaryLabelColor] : [NSColor labelColor];
    tf.lineBreakMode = NSLineBreakByWordWrapping;
    return tf;
}

NSButton* make_checkbox(NSString* title, NSRect frame, id target, SEL action)
{
    NSButton* b = [NSButton checkboxWithTitle:title target:target action:action];
    b.frame = frame;
    b.font = [NSFont systemFontOfSize:12.0];
    return b;
}

NSButton* make_radio(NSString* title, NSRect frame, id target, SEL action)
{
    NSButton* b = [NSButton radioButtonWithTitle:title target:target action:action];
    b.frame = frame;
    b.font = [NSFont systemFontOfSize:12.0];
    return b;
}

NSBox* make_box(NSString* title, NSRect frame)
{
    NSBox* box = [[NSBox alloc] initWithFrame:frame];
    box.title = title;
    box.titlePosition = NSAtTop;
    box.boxType = NSBoxPrimary;
    return box;
}

NSString* music_source_label(int m)
{
    if (m == kMacMusicMenu) return @"Music source: menu theme (menu bar chooses it)";
    if (m == kMacMusicPc) return @"Music source: Mac audio (menu bar chooses it)";
    return @"Music source: none (menu bar chooses it)";
}

}   // namespace

// ---- Model outline tree item ------------------------------------------------

@interface FuriaModelItem : NSObject
@property (nonatomic, assign) int nodeIndex;
@property (nonatomic, assign) BOOL isFolder;
@property (nonatomic, copy) NSString* name;
@property (nonatomic, copy) NSString* relPath;
@property (nonatomic, strong) NSMutableArray<FuriaModelItem*>* children;
@property (nonatomic, weak) FuriaModelItem* parent;
@property (nonatomic, assign) NSControlStateValue checkState;
@end

@implementation FuriaModelItem
- (instancetype)init {
    if ((self = [super init])) {
        _children = [NSMutableArray array];
        _checkState = NSControlStateValueOff;
    }
    return self;
}
@end

// ---- Swatch view ------------------------------------------------------------

@interface FuriaSwatchView : NSView
@property (nonatomic, strong) NSColor* swatchColor;
@property (nonatomic, assign) BOOL dimmed;
@end

@implementation FuriaSwatchView
- (void)drawRect:(NSRect)dirtyRect {
    [super drawRect:dirtyRect];
    NSColor* fill = self.swatchColor ?: [NSColor grayColor];
    if (self.dimmed) fill = [fill blendedColorWithFraction:0.65 ofColor:[NSColor windowBackgroundColor]];
    [fill setFill];
    NSBezierPath* path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 1, 1) xRadius:3 yRadius:3];
    [path fill];
    [[NSColor gridColor] setStroke];
    path.lineWidth = 1.0;
    [path stroke];
}
@end

// ---- Settings window controller ---------------------------------------------

@interface FuriaSettingsController : NSWindowController <NSWindowDelegate, NSOutlineViewDataSource, NSOutlineViewDelegate> {
@public
    MacSettingsCallbacks cbs_;
    MacSettings editing_;
    MacRendererInfo rinfo_;
    BOOL loginItemOn_;
    BOOL modelsDirty_;
    std::vector<FuryModelNode> scanNodes_;
}
@property (nonatomic, strong) NSMutableArray<FuriaModelItem*>* rootItems;
@property (nonatomic, strong) NSMutableArray<FuriaModelItem*>* allItems;

// Display & Performance
@property (nonatomic, strong) NSPopUpButton* resPopup;
@property (nonatomic, strong) NSTextField* resHintLabel;
@property (nonatomic, strong) NSButton* glitchBtn;
@property (nonatomic, strong) NSButton* allDisplaysBtn;
@property (nonatomic, strong) NSButton* loginBtn;
@property (nonatomic, strong) NSTextField* gpuLabel;
@property (nonatomic, strong) NSPopUpButton* perfPopup;
@property (nonatomic, strong) NSButton* pauseLowPowerBtn;
@property (nonatomic, strong) NSButton* pauseBatteryBtn;

// Pause
@property (nonatomic, strong) NSButton* pauseFsBtn;
@property (nonatomic, strong) NSButton* pauseCovBtn;

// Music
@property (nonatomic, strong) NSSlider* respSlider;
@property (nonatomic, strong) NSTextField* respVal;
@property (nonatomic, strong) NSTextField* musicSourceLabel;

// Effects
@property (nonatomic, strong) NSMutableDictionary<NSString*, NSButton*>* fxButtons;

// Colours
@property (nonatomic, strong) NSButton* colGameBtn;
@property (nonatomic, strong) NSButton* colHueBtn;
@property (nonatomic, strong) NSButton* colCustomBtn;
@property (nonatomic, strong) NSSlider* hueSlider;
@property (nonatomic, strong) NSTextField* hueVal;
@property (nonatomic, strong) FuriaSwatchView* hueSwatchP;
@property (nonatomic, strong) FuriaSwatchView* hueSwatchR;
@property (nonatomic, strong) NSColorWell* customWellP;
@property (nonatomic, strong) NSColorWell* customWellR;
@property (nonatomic, strong) FuriaSwatchView* customSwatchP;
@property (nonatomic, strong) FuriaSwatchView* customSwatchR;

// Models
@property (nonatomic, strong) NSOutlineView* outline;
@property (nonatomic, strong) NSButton* previewBtn;
@property (nonatomic, strong) NSSlider* holdSlider;
@property (nonatomic, strong) NSTextField* holdVal;
@property (nonatomic, strong) NSSlider* waitSlider;
@property (nonatomic, strong) NSTextField* waitVal;
@property (nonatomic, strong) NSTextField* modelRootLabel;

// Footer
@property (nonatomic, strong) NSTextField* statusLabel;

- (instancetype)initWithCallbacks:(const MacSettingsCallbacks&)cbs;
- (void)loadFromHost;
- (void)updateStatus:(NSString*)text;
@end

static FuriaSettingsController* g_settings_ctrl = nil;

@implementation FuriaSettingsController

- (instancetype)initWithCallbacks:(const MacSettingsCallbacks&)cbs {
    NSRect frame = NSMakeRect(0, 0, 920, 620);
    NSWindow* win = [[NSWindow alloc] initWithContentRect:frame
                                                styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                           NSWindowStyleMaskMiniaturizable)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    win.title = @"FURIA-LWP Settings";
    win.releasedWhenClosed = NO;
    [win center];

    if ((self = [super initWithWindow:win])) {
        cbs_ = cbs;
        win.delegate = self;
        _rootItems = [NSMutableArray array];
        _allItems = [NSMutableArray array];
        _fxButtons = [NSMutableDictionary dictionary];
        [self buildUI];
        [self loadFromHost];
    }
    return self;
}

- (NSButton*)addFxBox:(NSString*)title key:(const char*)key inView:(NSView*)v y:(CGFloat)y {
    NSButton* cb = make_checkbox(title, NSMakeRect(8, y, v.bounds.size.width - 14, 18), self, @selector(onFxToggled:));
    NSString* k = [NSString stringWithUTF8String:key];
    cb.identifier = k;
    [v addSubview:cb];
    self.fxButtons[k] = cb;
    return cb;
}

- (void)buildUI {
    NSView* root = self.window.contentView;

    // ===================== Column 1 (x=14, w=292) =====================

    // Display
    NSBox* bDisp = make_box(@"Display", NSMakeRect(14, 452, 292, 156));
    [root addSubview:bDisp];
    NSView* dC = bDisp.contentView;
    [dC addSubview:make_label(@"Resolution:", NSMakeRect(8, 104, 70, 18), NO)];
    self.resPopup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(76, 100, 200, 24) pullsDown:NO];
    self.resPopup.target = self;
    self.resPopup.action = @selector(onResChanged:);
    [dC addSubview:self.resPopup];
    self.resHintLabel = make_label(@"", NSMakeRect(8, 72, 268, 26), YES);
    [dC addSubview:self.resHintLabel];
    self.glitchBtn = make_checkbox(@"Glitch effect", NSMakeRect(8, 50, 260, 18), self, @selector(onSimpleChanged:));
    self.allDisplaysBtn = make_checkbox(@"Show on all displays", NSMakeRect(8, 28, 260, 18), self, @selector(onSimpleChanged:));
    self.loginBtn = make_checkbox(@"Open at login", NSMakeRect(8, 6, 260, 18), self, @selector(onSimpleChanged:));
    [dC addSubview:self.glitchBtn];
    [dC addSubview:self.allDisplaysBtn];
    [dC addSubview:self.loginBtn];

    // Performance & Power
    NSBox* bPerf = make_box(@"Performance & power", NSMakeRect(14, 318, 292, 128));
    [root addSubview:bPerf];
    NSView* pfC = bPerf.contentView;
    self.gpuLabel = make_label(@"GPU:", NSMakeRect(8, 84, 268, 16), YES);
    self.gpuLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [pfC addSubview:self.gpuLabel];
    [pfC addSubview:make_label(@"Detail:", NSMakeRect(8, 54, 48, 18), NO)];
    self.perfPopup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(56, 50, 220, 24) pullsDown:NO];
    [self.perfPopup addItemsWithTitles:@[
        @"Full (1:1 game)",
        @"Balanced (lighter GPU)",
        @"Minimal (lowest GPU)",
        @"Custom",
    ]];
    self.perfPopup.target = self;
    self.perfPopup.action = @selector(onPerfPresetChanged:);
    [pfC addSubview:self.perfPopup];
    self.pauseLowPowerBtn = make_checkbox(@"Pause in Low Power Mode", NSMakeRect(8, 28, 264, 18), self, @selector(onSimpleChanged:));
    self.pauseBatteryBtn = make_checkbox(@"Pause on battery", NSMakeRect(8, 6, 264, 18), self, @selector(onSimpleChanged:));
    [pfC addSubview:self.pauseLowPowerBtn];
    [pfC addSubview:self.pauseBatteryBtn];

    // Music reaction
    NSBox* bMusic = make_box(@"Music reaction", NSMakeRect(14, 158, 292, 154));
    [root addSubview:bMusic];
    NSView* mC = bMusic.contentView;
    [self addFxBox:@"React to music" key:"music" inView:mC y:110];
    [self addFxBox:@"Particle pulse" key:"particle_pulse" inView:mC y:89];
    [self addFxBox:@"Glow attack (halo flares on beat)" key:"glow_pulse" inView:mC y:68];
    [self addFxBox:@"Wave follows the music" key:"wave" inView:mC y:47];
    [mC addSubview:make_label(@"Mac audio response:", NSMakeRect(8, 22, 126, 16), NO)];
    self.respSlider = [NSSlider sliderWithValue:20 minValue:10 maxValue:40 target:self action:@selector(onRespSlider:)];
    self.respSlider.frame = NSMakeRect(132, 20, 108, 20);
    [mC addSubview:self.respSlider];
    self.respVal = make_label(@"2.0", NSMakeRect(244, 22, 34, 16), NO);
    [mC addSubview:self.respVal];
    self.musicSourceLabel = make_label(@"", NSMakeRect(8, 3, 268, 15), YES);
    [mC addSubview:self.musicSourceLabel];

    // Particles
    NSBox* bPart = make_box(@"Particles", NSMakeRect(14, 52, 292, 100));
    [root addSubview:bPart];
    NSView* ptC = bPart.contentView;
    [self addFxBox:@"Colour ramp" key:"colour_ramp" inView:ptC y:58];
    [self addFxBox:@"Fog" key:"fog" inView:ptC y:39];
    [self addFxBox:@"Depth of field" key:"dof" inView:ptC y:20];
    [self addFxBox:@"Brightness pulse at start-up" key:"start_pulse" inView:ptC y:2];

    // ===================== Column 2 (x=314, w=286) =====================

    // Camera and paths
    NSBox* bCam = make_box(@"Camera and paths", NSMakeRect(314, 434, 286, 174));
    [root addSubview:bCam];
    NSView* cmC = bCam.contentView;
    [self addFxBox:@"Camera motion" key:"camera_motion" inView:cmC y:128];
    [cmC addSubview:make_label(@"Off: each shot holds its first camera position.", NSMakeRect(24, 108, 246, 16), YES)];
    [self addFxBox:@"Static shots" key:"paths_static" inView:cmC y:82];
    [self addFxBox:@"Morphing shots" key:"paths_morph" inView:cmC y:60];
    [self addFxBox:@"Dynamic shots" key:"paths_dynamic" inView:cmC y:38];
    [cmC addSubview:make_label(@"All three off counts as all on.", NSMakeRect(24, 18, 246, 16), YES)];

    // Post effects
    NSBox* bPost = make_box(@"Post effects", NSMakeRect(314, 154, 286, 272));
    [root addSubview:bPost];
    NSView* poC = bPost.contentView;
    [self addFxBox:@"Trail (particle afterimage)" key:"trail" inView:poC y:222];
    [self addFxBox:@"Glow halo" key:"glow" inView:poC y:198];
    [self addFxBox:@"Smear band" key:"band" inView:poC y:174];
    [self addFxBox:@"Scanlines" key:"scanlines" inView:poC y:150];
    [self addFxBox:@"Bloom" key:"bloom" inView:poC y:126];
    [self addFxBox:@"Auto exposure" key:"exposure" inView:poC y:102];
    [poC addSubview:make_label(@"Off: brightness held at the recorded level.", NSMakeRect(24, 82, 246, 16), YES)];
    [self addFxBox:@"Start effect (glitch at launch)" key:"start_effect" inView:poC y:54];
    [poC addSubview:make_label(@"Glow halo, Smear band, Scanlines and Bloom rebuild the scene (~0.2 s) on Apply.",
                               NSMakeRect(8, 10, 260, 32), YES)];

    // Pause
    NSBox* bPause = make_box(@"Pause", NSMakeRect(314, 54, 286, 94));
    [root addSubview:bPause];
    NSView* psC = bPause.contentView;
    self.pauseFsBtn = make_checkbox(@"Pause when an app is fullscreen", NSMakeRect(8, 42, 260, 18), self, @selector(onSimpleChanged:));
    self.pauseCovBtn = make_checkbox(@"Pause when the desktop is covered", NSMakeRect(8, 18, 260, 18), self, @selector(onSimpleChanged:));
    [psC addSubview:self.pauseFsBtn];
    [psC addSubview:self.pauseCovBtn];

    // ===================== Column 3 (x=608, w=298) =====================

    // Models
    NSBox* bMod = make_box(@"Models", NSMakeRect(608, 226, 298, 382));
    [root addSubview:bMod];
    NSView* mdC = bMod.contentView;

    NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(8, 148, 274, 202)];
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSBezelBorder;
    self.outline = [[NSOutlineView alloc] initWithFrame:scroll.bounds];
    NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:@"name"];
    col.width = 254;
    [self.outline addTableColumn:col];
    self.outline.outlineTableColumn = col;
    self.outline.headerView = nil;
    self.outline.rowHeight = 20;
    self.outline.dataSource = self;
    self.outline.delegate = self;
    scroll.documentView = self.outline;
    [mdC addSubview:scroll];

    self.previewBtn = [NSButton buttonWithTitle:@"Preview" target:self action:@selector(onPreview:)];
    self.previewBtn.frame = NSMakeRect(8, 114, 78, 26);
    self.previewBtn.enabled = NO;
    NSButton* openFolderBtn = [NSButton buttonWithTitle:@"Open folder" target:self action:@selector(onOpenFolder:)];
    openFolderBtn.frame = NSMakeRect(92, 114, 98, 26);
    NSButton* refreshBtn = [NSButton buttonWithTitle:@"Refresh" target:self action:@selector(onRefreshModels:)];
    refreshBtn.frame = NSMakeRect(196, 114, 86, 26);
    [mdC addSubview:self.previewBtn];
    [mdC addSubview:openFolderBtn];
    [mdC addSubview:refreshBtn];

    [mdC addSubview:make_label(@"Keep each model for at least:", NSMakeRect(8, 90, 188, 16), NO)];
    self.holdVal = make_label(@"game", NSMakeRect(202, 90, 78, 16), NO);
    self.holdVal.alignment = NSTextAlignmentRight;
    [mdC addSubview:self.holdVal];
    self.holdSlider = [NSSlider sliderWithValue:0 minValue:0 maxValue:(kNumHold - 1) target:self action:@selector(onHoldSlider:)];
    self.holdSlider.frame = NSMakeRect(8, 66, 274, 22);
    self.holdSlider.allowsTickMarkValuesOnly = YES;
    self.holdSlider.numberOfTickMarks = kNumHold;
    [mdC addSubview:self.holdSlider];

    [mdC addSubview:make_label(@"Wait between morphs at least:", NSMakeRect(8, 44, 192, 16), NO)];
    self.waitVal = make_label(@"game", NSMakeRect(202, 44, 78, 16), NO);
    self.waitVal.alignment = NSTextAlignmentRight;
    [mdC addSubview:self.waitVal];
    self.waitSlider = [NSSlider sliderWithValue:0 minValue:0 maxValue:(kNumWait - 1) target:self action:@selector(onWaitSlider:)];
    self.waitSlider.frame = NSMakeRect(8, 20, 274, 22);
    self.waitSlider.allowsTickMarkValuesOnly = YES;
    self.waitSlider.numberOfTickMarks = kNumWait;
    [mdC addSubview:self.waitSlider];

    self.modelRootLabel = make_label(@"", NSMakeRect(8, 2, 274, 15), YES);
    self.modelRootLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [mdC addSubview:self.modelRootLabel];

    // Colours
    NSBox* bCol = make_box(@"Colours", NSMakeRect(608, 54, 298, 166));
    [root addSubview:bCol];
    NSView* cC = bCol.contentView;
    self.colGameBtn = make_radio(@"Game colours", NSMakeRect(8, 116, 114, 18), self, @selector(onColModeChanged:));
    self.colHueBtn = make_radio(@"Hue shift", NSMakeRect(126, 116, 92, 18), self, @selector(onColModeChanged:));
    self.hueSlider = [NSSlider sliderWithValue:0 minValue:0 maxValue:360 target:self action:@selector(onHueSlider:)];
    self.hueSlider.frame = NSMakeRect(10, 88, 158, 22);
    self.hueVal = make_label(@"0°", NSMakeRect(172, 90, 38, 18), NO);
    self.hueSwatchP = [[FuriaSwatchView alloc] initWithFrame:NSMakeRect(214, 90, 28, 18)];
    self.hueSwatchR = [[FuriaSwatchView alloc] initWithFrame:NSMakeRect(248, 90, 28, 18)];

    self.colCustomBtn = make_radio(@"Custom colours", NSMakeRect(8, 60, 140, 18), self, @selector(onColModeChanged:));
    [cC addSubview:make_label(@"Particles", NSMakeRect(12, 32, 56, 16), YES)];
    self.customWellP = [[NSColorWell alloc] initWithFrame:NSMakeRect(68, 29, 36, 22)];
    self.customWellP.target = self;
    self.customWellP.action = @selector(onCustomColorP:);
    self.customSwatchP = [[FuriaSwatchView alloc] initWithFrame:NSMakeRect(108, 31, 18, 18)];

    [cC addSubview:make_label(@"Ramp", NSMakeRect(138, 32, 38, 16), YES)];
    self.customWellR = [[NSColorWell alloc] initWithFrame:NSMakeRect(176, 29, 36, 22)];
    self.customWellR.target = self;
    self.customWellR.action = @selector(onCustomColorR:);
    self.customSwatchR = [[FuriaSwatchView alloc] initWithFrame:NSMakeRect(216, 31, 18, 18)];

    [cC addSubview:make_label(@"Hue & saturation only; brightness stays the game's.",
                              NSMakeRect(8, 6, 272, 16), YES)];

    [cC addSubview:self.colGameBtn];
    [cC addSubview:self.colHueBtn];
    [cC addSubview:self.hueSlider];
    [cC addSubview:self.hueVal];
    [cC addSubview:self.hueSwatchP];
    [cC addSubview:self.hueSwatchR];
    [cC addSubview:self.colCustomBtn];
    [cC addSubview:self.customWellP];
    [cC addSubview:self.customSwatchP];
    [cC addSubview:self.customWellR];
    [cC addSubview:self.customSwatchR];

    // ===================== Footer =====================
    self.statusLabel = make_label(@"", NSMakeRect(16, 16, 606, 18), YES);
    self.statusLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [root addSubview:self.statusLabel];

    NSButton* defBtn = [NSButton buttonWithTitle:@"Default" target:self action:@selector(onDefault:)];
    defBtn.frame = NSMakeRect(636, 12, 84, 28);
    NSButton* saveBtn = [NSButton buttonWithTitle:@"Save" target:self action:@selector(onSave:)];
    saveBtn.frame = NSMakeRect(728, 12, 84, 28);
    saveBtn.keyEquivalent = @"\r";
    NSButton* applyBtn = [NSButton buttonWithTitle:@"Apply" target:self action:@selector(onApply:)];
    applyBtn.frame = NSMakeRect(820, 12, 84, 28);
    [root addSubview:defBtn];
    [root addSubview:saveBtn];
    [root addSubview:applyBtn];
}

// ---- Populate controls from host -------------------------------------------

- (void)loadFromHost {
    if (cbs_.current_settings) editing_ = cbs_.current_settings();
    if (cbs_.renderer_info) rinfo_ = cbs_.renderer_info();
    loginItemOn_ = macos_login_item_enabled();
    modelsDirty_ = NO;

    if (editing_.music < 0 || (editing_.music == kMacMusicMenu && !rinfo_.has_theme))
        editing_.music = rinfo_.has_theme ? kMacMusicMenu : kMacMusicNone;

    [self syncControlsFromEditing];
    [self rebuildModelTree];
    [self updateStatus:[NSString stringWithUTF8String:rinfo_.status.c_str()]];
}

- (void)rebuildResolutionPopup {
    [self.resPopup removeAllItems];
    auto addItem = ^(NSString* title, NSInteger tag, BOOL enabled) {
        NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
        mi.tag = tag;
        mi.enabled = enabled;
        [self.resPopup.menu addItem:mi];
    };
    NSString* autoTitle = (rinfo_.auto_w > 0 && rinfo_.auto_h > 0)
                              ? [NSString stringWithFormat:@"Auto — Match display (%ux%u)", rinfo_.auto_w, rinfo_.auto_h]
                              : @"Auto — Match display";
    addItem(autoTitle, 0, YES);
    addItem(@"720p (1280×720, 2× MSAA)", 720, YES);
    addItem(@"1080p (1920×1080 — fast)", 1080, rinfo_.has_1080);
    addItem(@"1440p (2560×1440 — HiDPI)", 1440, rinfo_.has_1080);
    addItem(@"4K (3840×2160 — Ultra)", 2160, rinfo_.has_1080);
    addItem(@"5K (5120×2880 — Native Retina)", 2880, rinfo_.has_1080);

    // If user entered a custom height in settings.ini (e.g. 2236), keep it selectable.
    NSInteger wantTag = editing_.res <= 0 ? 0 : editing_.res;
    if (![self.resPopup selectItemWithTag:wantTag]) {
        addItem([NSString stringWithFormat:@"Custom (%dp)", editing_.res], wantTag, rinfo_.has_1080);
        [self.resPopup selectItemWithTag:wantTag];
    }
    self.resPopup.autoenablesItems = NO;
    self.resHintLabel.stringValue = rinfo_.res_suggestion.empty()
                                        ? @"Auto matches your display; 720p–5K available."
                                        : [NSString stringWithUTF8String:rinfo_.res_suggestion.c_str()];
}

- (void)syncControlsFromEditing {
    [self rebuildResolutionPopup];

    self.glitchBtn.state = editing_.glitch ? NSControlStateValueOn : NSControlStateValueOff;
    self.glitchBtn.enabled = rinfo_.has_fx;
    self.allDisplaysBtn.state = editing_.all_displays ? NSControlStateValueOn : NSControlStateValueOff;
    self.loginBtn.state = loginItemOn_ ? NSControlStateValueOn : NSControlStateValueOff;

    self.gpuLabel.stringValue = rinfo_.gpu_summary.empty()
                                    ? @"GPU: Detecting..."
                                    : [NSString stringWithFormat:@"GPU: %s", rinfo_.gpu_summary.c_str()];
    [self.perfPopup selectItemAtIndex:(NSInteger)macos_detect_perf_preset(editing_)];

    BOOL hasLowPowerAPI = NO;
    if (@available(macOS 12.0, *)) hasLowPowerAPI = YES;
    self.pauseLowPowerBtn.enabled = hasLowPowerAPI;
    self.pauseLowPowerBtn.state = editing_.pause_low_power ? NSControlStateValueOn : NSControlStateValueOff;
    self.pauseBatteryBtn.state = editing_.pause_on_battery ? NSControlStateValueOn : NSControlStateValueOff;

    self.pauseFsBtn.state = editing_.pause_fullscreen ? NSControlStateValueOn : NSControlStateValueOff;
    self.pauseCovBtn.state = editing_.pause_covered ? NSControlStateValueOn : NSControlStateValueOff;

    int rtenths = (int)llround(editing_.pc_response * 10.0f);
    rtenths = std::clamp(rtenths, 10, 40);
    self.respSlider.integerValue = rtenths;
    self.respVal.stringValue = [NSString stringWithFormat:@"%d.%d", rtenths / 10, rtenths % 10];
    self.respSlider.enabled = (editing_.music == kMacMusicPc);
    self.musicSourceLabel.stringValue = music_source_label(editing_.music);

    for (NSString* key in self.fxButtons) {
        NSButton* cb = self.fxButtons[key];
        cb.state = editing_.fx.get(key.UTF8String) ? NSControlStateValueOn : NSControlStateValueOff;
    }

    const FuryColours& c = editing_.fx.colours;
    self.colGameBtn.state = (c.mode == FuryColours::kGame) ? NSControlStateValueOn : NSControlStateValueOff;
    self.colHueBtn.state = (c.mode == FuryColours::kHue) ? NSControlStateValueOn : NSControlStateValueOff;
    self.colCustomBtn.state = (c.mode == FuryColours::kCustom) ? NSControlStateValueOn : NSControlStateValueOff;

    double hue = fmod((double)c.hue, 360.0);
    if (hue < 0.0) hue += 360.0;
    self.hueSlider.integerValue = (NSInteger)floor(hue + 0.5);
    [self updateColourSwatches];

    const int hstep = nearest_step(kHoldSteps, kNumHold, editing_.hold);
    self.holdSlider.integerValue = hstep;
    self.holdVal.stringValue = format_seconds(kHoldSteps[hstep]);

    const int wstep = nearest_step(kWaitSteps, kNumWait, editing_.morph_wait);
    self.waitSlider.integerValue = wstep;
    self.waitVal.stringValue = format_seconds(kWaitSteps[wstep]);
}

- (void)updateColourSwatches {
    const float grey[3] = { 0.5f, 0.5f, 0.5f };
    const float* gp = rinfo_.has_game_colours ? rinfo_.game_colours[0] : grey;
    const float* gr = rinfo_.has_game_colours ? rinfo_.game_colours[1] : grey;

    const int deg = (int)self.hueSlider.integerValue;
    self.hueVal.stringValue = [NSString stringWithFormat:@"%d°", deg];

    FuryColours hc = editing_.fx.colours;
    hc.mode = FuryColours::kHue;
    hc.hue = (float)deg;
    float hp[3], hr[3];
    fury_colours_resolve(hc, gp, gr, hp, hr);
    self.hueSwatchP.swatchColor = linear_to_swatch_color(hp);
    self.hueSwatchR.swatchColor = linear_to_swatch_color(hr);

    FuryColours cc = editing_.fx.colours;
    cc.mode = FuryColours::kCustom;
    float cp[3], cr[3];
    fury_colours_resolve(cc, gp, gr, cp, cr);
    NSColor* ccolP = linear_to_swatch_color(cp);
    NSColor* ccolR = linear_to_swatch_color(cr);
    self.customSwatchP.swatchColor = ccolP;
    self.customSwatchR.swatchColor = ccolR;
    self.customWellP.color = ccolP;
    self.customWellR.color = ccolR;

    const BOOL isHue = (editing_.fx.colours.mode == FuryColours::kHue);
    const BOOL isCus = (editing_.fx.colours.mode == FuryColours::kCustom);
    self.hueSlider.enabled = isHue;
    self.hueSwatchP.dimmed = !isHue;
    self.hueSwatchR.dimmed = !isHue;
    self.customWellP.enabled = isCus;
    self.customWellR.enabled = isCus;
    self.customSwatchP.dimmed = !isCus;
    self.customSwatchR.dimmed = !isCus;
    [self.hueSwatchP setNeedsDisplay:YES];
    [self.hueSwatchR setNeedsDisplay:YES];
    [self.customSwatchP setNeedsDisplay:YES];
    [self.customSwatchR setNeedsDisplay:YES];
}

// ---- Model tree -------------------------------------------------------------

static bool wsame_ci(const std::wstring& a, const std::wstring& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (towupper((wint_t)a[i]) != towupper((wint_t)b[i])) return false;
    return true;
}

- (void)rebuildModelTree {
    [self.rootItems removeAllObjects];
    [self.allItems removeAllObjects];

    const std::wstring root = rinfo_.model_root.empty() ? macos_models_root() : rinfo_.model_root;
    self.modelRootLabel.stringValue = [NSString stringWithFormat:@"Folder: %s", fury_utf8(root).c_str()];
    scanNodes_ = fury_models_scan(root);

    for (size_t i = 0; i < scanNodes_.size(); i++) {
        const FuryModelNode& n = scanNodes_[i];
        FuriaModelItem* item = [[FuriaModelItem alloc] init];
        item.nodeIndex = (int)i;
        item.isFolder = n.folder;
        item.name = [NSString stringWithUTF8String:fury_utf8(n.name).c_str()];
        item.relPath = [NSString stringWithUTF8String:fury_utf8(n.rel).c_str()];
        [self.allItems addObject:item];
    }
    for (size_t i = 0; i < scanNodes_.size(); i++) {
        const int p = scanNodes_[i].parent;
        FuriaModelItem* item = self.allItems[i];
        if (p >= 0 && p < (int)self.allItems.count) {
            item.parent = self.allItems[p];
            [self.allItems[p].children addObject:item];
        } else {
            [self.rootItems addObject:item];
        }
    }

    std::vector<std::wstring> activeSel = editing_.models;
    if (fury_models_resolve(root, activeSel).empty()) {
        activeSel = fury_models_default();
        if (fury_models_resolve(root, activeSel).empty()) {
            activeSel.clear();
            for (int idx : fury_models_top(scanNodes_)) activeSel.push_back(scanNodes_[idx].rel);
        }
    }

    std::vector<bool> direct(scanNodes_.size(), false);
    for (const std::wstring& s : activeSel) {
        const std::wstring norm = fury_models_norm(s);
        for (size_t i = 0; i < scanNodes_.size(); i++)
            if (wsame_ci(scanNodes_[i].rel, norm)) direct[i] = true;
    }
    std::vector<bool> eff(scanNodes_.size(), false);
    for (size_t i = 0; i < scanNodes_.size(); i++) {
        const int p = scanNodes_[i].parent;
        eff[i] = direct[i] || (p >= 0 && eff[p]);
        self.allItems[i].checkState = eff[i] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    for (FuriaModelItem* r in self.rootItems) [self recomputeFolderState:r];

    [self.outline reloadData];
    for (FuriaModelItem* r in self.rootItems) [self.outline expandItem:r];
    self.previewBtn.enabled = NO;
}

- (NSControlStateValue)recomputeFolderState:(FuriaModelItem*)item {
    if (!item.isFolder || item.children.count == 0) return item.checkState;
    int onCount = 0, offCount = 0;
    for (FuriaModelItem* ch in item.children) {
        const NSControlStateValue cs = [self recomputeFolderState:ch];
        if (cs == NSControlStateValueOn) onCount++;
        else if (cs == NSControlStateValueOff) offCount++;
    }
    if (onCount == (int)item.children.count) item.checkState = NSControlStateValueOn;
    else if (offCount == (int)item.children.count) item.checkState = NSControlStateValueOff;
    else item.checkState = NSControlStateValueMixed;
    return item.checkState;
}

- (void)setSubtree:(FuriaModelItem*)item state:(NSControlStateValue)st {
    item.checkState = st;
    for (FuriaModelItem* ch in item.children) [self setSubtree:ch state:st];
}

- (void)collectSelectedModels:(FuriaModelItem*)item into:(std::vector<std::wstring>&)out {
    if (item.checkState == NSControlStateValueOn) {
        out.push_back(fury_wide(item.relPath.UTF8String));
        return;
    }
    if (item.checkState == NSControlStateValueMixed) {
        for (FuriaModelItem* ch in item.children) [self collectSelectedModels:ch into:out];
    }
}

- (std::vector<std::wstring>)selectedModelsFromTree {
    std::vector<std::wstring> out;
    for (FuriaModelItem* r in self.rootItems) [self collectSelectedModels:r into:out];
    return out;
}

- (NSInteger)outlineView:(NSOutlineView*)ov numberOfChildrenOfItem:(id)item {
    (void)ov;
    return item ? ((FuriaModelItem*)item).children.count : self.rootItems.count;
}

- (id)outlineView:(NSOutlineView*)ov child:(NSInteger)index ofItem:(id)item {
    (void)ov;
    return item ? ((FuriaModelItem*)item).children[index] : self.rootItems[index];
}

- (BOOL)outlineView:(NSOutlineView*)ov isItemExpandable:(id)item {
    (void)ov;
    FuriaModelItem* mi = (FuriaModelItem*)item;
    return mi.isFolder && mi.children.count > 0;
}

- (NSView*)outlineView:(NSOutlineView*)ov viewForTableColumn:(NSTableColumn*)col item:(id)item {
    (void)col;
    FuriaModelItem* mi = (FuriaModelItem*)item;
    NSButton* cb = [ov makeViewWithIdentifier:@"chk" owner:self];
    if (!cb) {
        cb = [NSButton checkboxWithTitle:@"" target:self action:@selector(onModelCheck:)];
        cb.identifier = @"chk";
        cb.font = [NSFont systemFontOfSize:12.0];
        cb.allowsMixedState = YES;
    }
    cb.title = mi.isFolder ? [NSString stringWithFormat:@"%@ (%lu)", mi.name, (unsigned long)mi.children.count]
                           : mi.name;
    cb.state = mi.checkState;
    cb.tag = mi.nodeIndex;
    return cb;
}

- (void)outlineViewSelectionDidChange:(NSNotification*)note {
    (void)note;
    NSInteger row = self.outline.selectedRow;
    FuriaModelItem* mi = row >= 0 ? [self.outline itemAtRow:row] : nil;
    self.previewBtn.enabled = (mi != nil && !mi.isFolder);
}

// ---- Actions ----------------------------------------------------------------

- (void)onResChanged:(id)sender {
    (void)sender;
    NSMenuItem* sel = self.resPopup.selectedItem;
    editing_.res = sel ? (int)sel.tag : 0;
    [self.perfPopup selectItemAtIndex:(NSInteger)macos_detect_perf_preset(editing_)];
}

- (void)onSimpleChanged:(id)sender {
    (void)sender;
    editing_.glitch = (self.glitchBtn.state == NSControlStateValueOn);
    editing_.fx.glitch = editing_.glitch;
    editing_.all_displays = (self.allDisplaysBtn.state == NSControlStateValueOn);
    loginItemOn_ = (self.loginBtn.state == NSControlStateValueOn);
    editing_.pause_low_power = (self.pauseLowPowerBtn.state == NSControlStateValueOn);
    editing_.pause_on_battery = (self.pauseBatteryBtn.state == NSControlStateValueOn);
    editing_.pause_fullscreen = (self.pauseFsBtn.state == NSControlStateValueOn);
    editing_.pause_covered = (self.pauseCovBtn.state == NSControlStateValueOn);
    [self.perfPopup selectItemAtIndex:(NSInteger)macos_detect_perf_preset(editing_)];
}

- (void)onPerfPresetChanged:(id)sender {
    (void)sender;
    const MacPerfPreset p = (MacPerfPreset)self.perfPopup.indexOfSelectedItem;
    if (p == kMacPerfCustom) return;
    macos_apply_perf_preset(editing_, p);
    [self syncControlsFromEditing];
}

- (void)onRespSlider:(id)sender {
    (void)sender;
    const int p = (int)self.respSlider.integerValue;
    editing_.pc_response = (float)p / 10.0f;
    self.respVal.stringValue = [NSString stringWithFormat:@"%d.%d", p / 10, p % 10];
}

- (void)onFxToggled:(NSButton*)sender {
    if (!sender.identifier) return;
    editing_.fx.set(sender.identifier.UTF8String, sender.state == NSControlStateValueOn);
    [self.perfPopup selectItemAtIndex:(NSInteger)macos_detect_perf_preset(editing_)];
}

- (void)onColModeChanged:(id)sender {
    if (sender == self.colHueBtn) editing_.fx.colours.mode = FuryColours::kHue;
    else if (sender == self.colCustomBtn) editing_.fx.colours.mode = FuryColours::kCustom;
    else editing_.fx.colours.mode = FuryColours::kGame;
    self.colGameBtn.state = (editing_.fx.colours.mode == FuryColours::kGame) ? NSControlStateValueOn : NSControlStateValueOff;
    self.colHueBtn.state = (editing_.fx.colours.mode == FuryColours::kHue) ? NSControlStateValueOn : NSControlStateValueOff;
    self.colCustomBtn.state = (editing_.fx.colours.mode == FuryColours::kCustom) ? NSControlStateValueOn : NSControlStateValueOff;
    [self updateColourSwatches];
}

- (void)onHueSlider:(id)sender {
    (void)sender;
    editing_.fx.colours.hue = (float)self.hueSlider.integerValue;
    [self updateColourSwatches];
}

- (void)onCustomColorP:(NSColorWell*)sender {
    float h = 0, s = 0;
    if (srgb_nscolor_to_hs(sender.color, h, s)) {
        editing_.fx.colours.h[0] = h;
        editing_.fx.colours.s[0] = s;
        [self updateColourSwatches];
    }
}

- (void)onCustomColorR:(NSColorWell*)sender {
    float h = 0, s = 0;
    if (srgb_nscolor_to_hs(sender.color, h, s)) {
        editing_.fx.colours.h[1] = h;
        editing_.fx.colours.s[1] = s;
        [self updateColourSwatches];
    }
}

- (void)onModelCheck:(NSButton*)sender {
    const int idx = (int)sender.tag;
    if (idx < 0 || idx >= (int)self.allItems.count) return;
    FuriaModelItem* item = self.allItems[idx];
    const NSControlStateValue next = (item.checkState == NSControlStateValueOn)
                                         ? NSControlStateValueOff
                                         : NSControlStateValueOn;
    [self setSubtree:item state:next];
    for (FuriaModelItem* r in self.rootItems) [self recomputeFolderState:r];
    modelsDirty_ = YES;
    [self.outline reloadData];
}

- (void)onHoldSlider:(id)sender {
    (void)sender;
    const int i = std::clamp((int)self.holdSlider.integerValue, 0, kNumHold - 1);
    editing_.hold = (float)kHoldSteps[i];
    self.holdVal.stringValue = format_seconds(kHoldSteps[i]);
}

- (void)onWaitSlider:(id)sender {
    (void)sender;
    const int i = std::clamp((int)self.waitSlider.integerValue, 0, kNumWait - 1);
    editing_.morph_wait = (float)kWaitSteps[i];
    self.waitVal.stringValue = format_seconds(kWaitSteps[i]);
}

- (void)onPreview:(id)sender {
    (void)sender;
    NSInteger row = self.outline.selectedRow;
    FuriaModelItem* mi = row >= 0 ? [self.outline itemAtRow:row] : nil;
    if (!mi || mi.isFolder || !cbs_.preview_model) return;
    const std::wstring root = rinfo_.model_root.empty() ? macos_models_root() : rinfo_.model_root;
    const std::wstring full = root + L"/" + fury_wide(mi.relPath.UTF8String);
    cbs_.preview_model(full);
}

- (void)onOpenFolder:(id)sender {
    (void)sender;
    const std::wstring root = rinfo_.model_root.empty() ? macos_models_root() : rinfo_.model_root;
    NSString* p = [NSString stringWithUTF8String:fury_utf8(root).c_str()];
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:p]];
}

- (void)onRefreshModels:(id)sender {
    (void)sender;
    if (cbs_.renderer_info) rinfo_ = cbs_.renderer_info();
    [self rebuildModelTree];
    modelsDirty_ = YES;
}

- (void)onDefault:(id)sender {
    (void)sender;
    const int keepRes = editing_.res;
    const bool keepFs = editing_.pause_fullscreen;
    const bool keepCov = editing_.pause_covered;
    const bool keepAll = editing_.all_displays;
    const bool keepLowPower = editing_.pause_low_power;
    const bool keepBattery = editing_.pause_on_battery;
    editing_ = MacSettings();
    editing_.res = keepRes;
    editing_.pause_fullscreen = keepFs;
    editing_.pause_covered = keepCov;
    editing_.all_displays = keepAll;
    editing_.pause_low_power = keepLowPower;
    editing_.pause_on_battery = keepBattery;
    editing_.music = rinfo_.has_theme ? kMacMusicMenu : kMacMusicNone;
    [self syncControlsFromEditing];
    [self rebuildModelTree];
    modelsDirty_ = YES;
}

- (void)applyEdits {
    const std::vector<std::wstring> sel = [self selectedModelsFromTree];
    if (!sel.empty()) editing_.models = sel;
    macos_set_login_item(loginItemOn_);
    if (cbs_.apply) cbs_.apply(editing_, modelsDirty_);
    modelsDirty_ = NO;
}

- (void)onApply:(id)sender {
    (void)sender;
    [self applyEdits];
}

- (void)onSave:(id)sender {
    (void)sender;
    [self applyEdits];
    [self.window close];
}

- (void)updateStatus:(NSString*)text {
    self.statusLabel.stringValue = text ?: @"";
}

- (void)windowWillClose:(NSNotification*)note {
    (void)note;
    if ([NSColorPanel sharedColorPanelExists]) [[NSColorPanel sharedColorPanel] orderOut:nil];
}

@end

// ---- C++ public API ---------------------------------------------------------

void macos_settings_open(const MacSettingsCallbacks& cbs)
{
    dispatch_block_t block = ^{
        if (!g_settings_ctrl) {
            g_settings_ctrl = [[FuriaSettingsController alloc] initWithCallbacks:cbs];
        } else {
            g_settings_ctrl->cbs_ = cbs;
            [g_settings_ctrl loadFromHost];
        }
        [NSApp activateIgnoringOtherApps:YES];
        [g_settings_ctrl showWindow:nil];
        [g_settings_ctrl.window makeKeyAndOrderFront:nil];
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

void macos_settings_set_status(const std::string& status)
{
    NSString* s = [NSString stringWithUTF8String:status.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_settings_ctrl) [g_settings_ctrl updateStatus:s];
    });
}

void macos_settings_refresh_from_host()
{
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_settings_ctrl && g_settings_ctrl.window.isVisible) [g_settings_ctrl loadFromHost];
    });
}

void macos_settings_close()
{
    if (g_settings_ctrl) {
        [g_settings_ctrl.window close];
        g_settings_ctrl = nil;
    }
}
