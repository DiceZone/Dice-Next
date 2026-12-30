// The tray icon on macOS, an item in the menu bar.
//
// AppKit is loaded at run time and only in the helper process: a core without
// the icon, such as one started by launchd, needs none of it. Its classes are
// therefore looked up by name.
#import <AppKit/AppKit.h>
#include <cstring>
#include <dlfcn.h>
#include <string>

#include "tray_icon.h"
#include "tray_posix.h"

@interface DiceNextTray : NSObject
@property(nonatomic, copy) NSURL* folder;
@property(nonatomic, copy) NSURL* address;
@end

@implementation DiceNextTray
- (void)open:(NSURL*)url {
    NSWorkspace* workspace = [NSClassFromString(@"NSWorkspace") sharedWorkspace];
    [workspace openURL:url];
}
- (void)openFolder:(id)sender {
    [self open:self.folder];
}
- (void)openWeb:(id)sender {
    [self open:self.address];
}
- (void)quit:(id)sender {
    dice::tray_detail::tellCore("quit");
}
@end

namespace {

/// Whether someone is logged in to the desktop with this session.
bool hasDesktop() {
    using CopySession = CFDictionaryRef (*)();
    const auto copySession = reinterpret_cast<CopySession>(::dlsym(RTLD_DEFAULT, "CGSessionCopyCurrentDictionary"));
    CFDictionaryRef session = copySession ? copySession() : nullptr;
    if (!session) return false;
    CFRelease(session);
    return true;
}

NSImage* iconImage() {
    namespace icon = dice::tray_icon;
    NSBitmapImageRep* pixels = [[NSClassFromString(@"NSBitmapImageRep") alloc]
        initWithBitmapDataPlanes:nil
                      pixelsWide:icon::size
                      pixelsHigh:icon::size
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:@"NSDeviceRGBColorSpace"   // NSDeviceRGBColorSpace itself is in AppKit
                    bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
                     bytesPerRow:icon::size * 4
                    bitsPerPixel:32];
    memcpy(pixels.bitmapData, icon::rgba, sizeof(icon::rgba));
    // Twice the size in points, for Retina displays.
    NSImage* image = [[NSClassFromString(@"NSImage") alloc] initWithSize:NSMakeSize(icon::size / 2.0, icon::size / 2.0)];
    [image addRepresentation:pixels];
    return image;
}

}  // namespace

namespace dice::tray_detail {

int runTrayIcon(uint16_t port, const std::string& folder) {
    @autoreleasepool {
        if (!::dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW) || !hasDesktop()) return 1;
        NSApplication* application = [NSClassFromString(@"NSApplication") sharedApplication];
        // No icon in the Dock and no menus of its own.
        [application setActivationPolicy:NSApplicationActivationPolicyAccessory];

        // Static: neither the menu nor the menu bar keeps these.
        static DiceNextTray* tray;
        static NSStatusItem* item;
        static dispatch_source_t input;
        tray = [DiceNextTray new];
        tray.folder = [NSURL fileURLWithPath:@(folder.c_str()) isDirectory:YES];
        tray.address = [NSURL URLWithString:[NSString stringWithFormat:@"http://localhost:%u/", port]];

        NSMenu* menu = [NSClassFromString(@"NSMenu") new];
        [menu addItemWithTitle:@(kOpenFolder) action:@selector(openFolder:) keyEquivalent:@""].target = tray;
        [menu addItemWithTitle:@(kOpenWeb) action:@selector(openWeb:) keyEquivalent:@""].target = tray;
        [menu addItem:[NSClassFromString(@"NSMenuItem") separatorItem]];
        [menu addItemWithTitle:@(kQuit) action:@selector(quit:) keyEquivalent:@""].target = tray;

        NSStatusBar* bar = [NSClassFromString(@"NSStatusBar") systemStatusBar];
        item = [bar statusItemWithLength:NSSquareStatusItemLength];
        item.button.image = iconImage();
        item.menu = menu;

        input =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, STDIN_FILENO, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(input, ^{
            std::string tooltip;
            bool changed = false;
            if (!readTooltip(tooltip, changed)) exit(0);
            if (changed) item.button.toolTip = @(tooltip.c_str());
        });
        dispatch_resume(input);
        tellCore("shown");
        [application run];
    }
    return 0;
}

}  // namespace dice::tray_detail
