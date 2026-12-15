#import <ScreenSaver/ScreenSaver.h>
#import <QuartzCore/CAMetalLayer.h>
#include "furia_renderer.h"
#include "furia_settings.h"
#include <algorithm>
#include <cmath>
#include <memory>

@interface FuriaScreenSaverView : ScreenSaverView {
    std::unique_ptr<MacRenderer> renderer_;
    CAMetalLayer* metal_;
}
@end

@implementation FuriaScreenSaverView
- (instancetype)initWithFrame:(NSRect)frame isPreview:(BOOL)preview {
    self = [super initWithFrame:frame isPreview:preview];
    if (self) {
        self.animationTimeInterval = 1.0 / 30.0;
        self.wantsLayer = YES;
        metal_ = [CAMetalLayer layer];
        metal_.opaque = YES;
        self.layer = metal_;
    }
    return self;
}
- (void)startAnimation {
    if (renderer_) return;
    [super startAnimation];
    NSBundle* bundle = [NSBundle bundleForClass:[FuriaScreenSaverView class]];
    macos_set_resource_dir(bundle.resourcePath.UTF8String);
    MacSettings settings;
    macos_settings_load(macos_settings_path(), settings);
    // A system host must never prompt for audio capture or use wallpaper pause rules.
    settings.music = kMacMusicMenu;
    settings.pause_fullscreen = false;
    settings.pause_covered = false;
    if (self.isPreview) { settings.res = 720; settings.fps = 30; }
    CGFloat scale = self.window ? self.window.backingScaleFactor : 1.0;
    metal_.contentsScale = scale;
    MacSurfaceSpec surface;
    surface.layer = metal_;
    surface.width = (uint32_t)std::max(1.0, std::round(self.bounds.size.width * scale));
    surface.height = (uint32_t)std::max(1.0, std::round(self.bounds.size.height * scale));
    renderer_.reset(new MacRenderer);
    std::string error;
    if (!renderer_->start(settings, {surface}, error)) {
        NSLog(@"FURIA-LWP screensaver: %s", error.c_str());
        renderer_.reset();
    }
}
- (void)stopAnimation {
    if (renderer_) { renderer_->stop(); renderer_.reset(); }
    [super stopAnimation];
}
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    [self updateSurface];
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self updateSurface];
}
- (void)updateSurface {
    if (!renderer_) return;
    CGFloat scale = self.window ? self.window.backingScaleFactor : 1.0;
    metal_.contentsScale = scale;
    renderer_->resize_surface(0, (uint32_t)std::max(1.0, std::round(self.bounds.size.width * scale)),
                                (uint32_t)std::max(1.0, std::round(self.bounds.size.height * scale)));
}
- (void)animateOneFrame { /* MacRenderer owns the bounded frame clock. */ }
- (BOOL)hasConfigureSheet { return NO; }
- (void)dealloc { if (renderer_) renderer_->stop(); }
@end
