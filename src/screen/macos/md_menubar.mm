#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>

#include "md_platform_internal.h"
#include "types.h"

#include <cstdio>
#include <cstring>

static NSImage *make_qr_image(NSString *payload, CGFloat size_pt) {
    if (!payload || payload.length == 0) {
        return nil;
    }
    NSData *data = [payload dataUsingEncoding:NSUTF8StringEncoding];
    CIFilter *filter = [CIFilter filterWithName:@"CIQRCodeGenerator"];
    if (!filter) {
        return nil;
    }
    [filter setValue:data forKey:@"inputMessage"];
    [filter setValue:@"M" forKey:@"inputCorrectionLevel"];
    CIImage *ci = filter.outputImage;
    if (!ci) {
        return nil;
    }
    CGFloat scale = size_pt / MAX(1.0, ci.extent.size.width);
    CIImage *scaled = [ci imageByApplyingTransform:CGAffineTransformMakeScale(scale, scale)];
    NSCIImageRep *rep = [NSCIImageRep imageRepWithCIImage:scaled];
    NSImage *img = [[NSImage alloc] initWithSize:NSMakeSize(size_pt, size_pt)];
    [img addRepresentation:rep];
    return img;
}

@interface FcMenubarController : NSObject <NSApplicationDelegate, NSPopoverDelegate> {
    Hub *_hub;
    ScreenHost *_screenHost;
    NSStatusItem *_statusItem;
    NSPopover *_popover;
    NSTimer *_refreshTimer;

    NSTextField *_titleLabel;
    NSTextField *_agentsLabel;
    NSTextField *_screenLabel;
    NSTextField *_permScreenLabel;
    NSTextField *_permAxLabel;
    NSImageView *_qrView;
    NSButton *_disconnectBtn;
    NSButton *_screenPermBtn;
    NSButton *_axPermBtn;
}
- (instancetype)initWithHub:(Hub *)hub screenHost:(ScreenHost *)sh;
@end

@implementation FcMenubarController

- (instancetype)initWithHub:(Hub *)hub screenHost:(ScreenHost *)sh {
    self = [super init];
    if (self) {
        _hub = hub;
        _screenHost = sh;
    }
    return self;
}

- (void)stopRefreshTimer {
    if (_refreshTimer != nil) {
        [_refreshTimer invalidate];
        _refreshTimer = nil;
    }
}

- (void)startRefreshTimer {
    [self stopRefreshTimer];
    _refreshTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                     target:self
                                                   selector:@selector(refreshUI)
                                                   userInfo:nil
                                                    repeats:YES];
}

- (NSViewController *)buildPopoverContent {
    NSViewController *vc = [[NSViewController alloc] init];
    NSView *root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 300, 410)];
    vc.view = root;

    _titleLabel = [NSTextField labelWithString:@"FastControl"];
    _titleLabel.font = [NSFont systemFontOfSize:15 weight:NSFontWeightSemibold];
    _titleLabel.frame = NSMakeRect(16, 374, 268, 22);
    [root addSubview:_titleLabel];

    _agentsLabel = [NSTextField labelWithString:@"Agents: 0 Running"];
    _agentsLabel.font = [NSFont systemFontOfSize:12 weight:NSFontWeightRegular];
    _agentsLabel.frame = NSMakeRect(16, 348, 268, 18);
    [root addSubview:_agentsLabel];

    _screenLabel = [NSTextField labelWithString:@"Screen: Idle"];
    _screenLabel.font = [NSFont systemFontOfSize:12 weight:NSFontWeightRegular];
    _screenLabel.frame = NSMakeRect(16, 326, 268, 18);
    [root addSubview:_screenLabel];

    _permScreenLabel = [NSTextField labelWithString:@"Screen Recording: Checking"];
    _permScreenLabel.font = [NSFont systemFontOfSize:11 weight:NSFontWeightRegular];
    _permScreenLabel.frame = NSMakeRect(16, 298, 180, 16);
    [root addSubview:_permScreenLabel];

    _screenPermBtn = [NSButton buttonWithTitle:@"Grant"
                                        target:self
                                        action:@selector(onGrantScreen:)];
    _screenPermBtn.frame = NSMakeRect(204, 292, 80, 26);
    [root addSubview:_screenPermBtn];

    _permAxLabel = [NSTextField labelWithString:@"Accessibility: Checking"];
    _permAxLabel.font = [NSFont systemFontOfSize:11 weight:NSFontWeightRegular];
    _permAxLabel.frame = NSMakeRect(16, 270, 180, 16);
    [root addSubview:_permAxLabel];

    _axPermBtn = [NSButton buttonWithTitle:@"Grant"
                                    target:self
                                    action:@selector(onGrantAx:)];
    _axPermBtn.frame = NSMakeRect(204, 264, 80, 26);
    [root addSubview:_axPermBtn];

    _qrView = [[NSImageView alloc] initWithFrame:NSMakeRect(60, 72, 180, 180)];
    _qrView.imageScaling = NSImageScaleProportionallyUpOrDown;
    [root addSubview:_qrView];

    _disconnectBtn = [NSButton buttonWithTitle:@"Stop Screen Stream"
                                        target:self
                                        action:@selector(onStopStream:)];
    _disconnectBtn.frame = NSMakeRect(16, 40, 268, 26);
    [root addSubview:_disconnectBtn];

    NSButton *quitBtn = [NSButton buttonWithTitle:@"Quit FastControl"
                                           target:self
                                           action:@selector(onQuit:)];
    quitBtn.frame = NSMakeRect(16, 10, 268, 26);
    [root addSubview:quitBtn];

    return vc;
}

- (void)refreshUI {
    @autoreleasepool {
        size_t running = 0u;
        if (_hub) {
            CodexEngine *cx = hub_codex(_hub);
            ClaudeManager *cm = hub_claude(_hub);
            AntigravityManager *ag = hub_antigravity(_hub);
            GrokManager *gr = hub_grok(_hub);
            if (cx) running += codex_running_count(cx);
            if (cm) running += claude_running_count(cm);
            if (ag) running += antigravity_running_count(ag);
            if (gr) running += grok_running_count(gr);
        }
        size_t clients = _hub ? hub_client_count(_hub) : 0u;
        _agentsLabel.stringValue = [NSString stringWithFormat:@"Agents: %zu Running, %zu Connected",
                                    running, clients];

        ScreenHostMetrics m;
        screen_host_get_metrics(_screenHost, &m);
        if (m.streaming) {
            _screenLabel.stringValue = [NSString stringWithFormat:@"Screen: Live %.1f FPS (%ux%u)",
                                        (double)m.fps_x10 / 10.0,
                                        (unsigned int)m.width,
                                        (unsigned int)m.height];
            _disconnectBtn.enabled = YES;
        } else {
            _screenLabel.stringValue = m.available
                ? [NSString stringWithFormat:@"Screen: Idle (UDP %u)", (unsigned int)m.udp_port]
                : @"Screen: Disabled";
            _disconnectBtn.enabled = NO;
        }

        _permScreenLabel.stringValue = m.perm_screen_recording
            ? @"Screen Recording: Granted"
            : @"Screen Recording: Required";
        _screenPermBtn.hidden = m.perm_screen_recording ? YES : NO;

        _permAxLabel.stringValue = m.perm_accessibility
            ? @"Accessibility: Granted"
            : @"Accessibility: Required";
        _axPermBtn.hidden = m.perm_accessibility ? YES : NO;

        if (_hub && _qrView.image == nil) {
            const RelayConfig *cfg = hub_config(_hub);
            char urls[16][256];
            char pin[65];
            size_t ucount = hub_get_addresses(_hub, urls, 16, pin, sizeof(pin));
            const char *url_ptrs[16];
            for (size_t i = 0; i < ucount; ++i) {
                url_ptrs[i] = urls[i];
            }
            char link[4096];
            if (cfg && ucount > 0 &&
                pairing_build_link(cfg->host_name, url_ptrs, ucount, cfg->token, pin, link, sizeof(link)) == STATUS_OK) {
                _qrView.image = make_qr_image([NSString stringWithUTF8String:link], 180.0);
            }
        }
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    _statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    _statusItem.button.title = @"FC";
    _statusItem.button.target = self;
    _statusItem.button.action = @selector(togglePopover:);

    _popover = [[NSPopover alloc] init];
    _popover.behavior = NSPopoverBehaviorTransient;
    _popover.delegate = self;
    _popover.contentViewController = [self buildPopoverContent];
}

- (void)togglePopover:(id)sender {
    (void)sender;
    if (_popover.isShown) {
        [_popover performClose:nil];
        [self stopRefreshTimer];
    } else if (_statusItem.button != nil) {
        [self refreshUI];
        [_popover showRelativeToRect:_statusItem.button.bounds
                              ofView:_statusItem.button
                       preferredEdge:NSRectEdgeMinY];
        [self startRefreshTimer];
    }
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    [self stopRefreshTimer];
}

- (void)onGrantScreen:(id)sender {
    (void)sender;
    md_host_request_screen_permission();
}

- (void)onGrantAx:(id)sender {
    (void)sender;
    md_host_request_accessibility_permission();
}

- (void)onStopStream:(id)sender {
    (void)sender;
    screen_host_disconnect_session(_screenHost);
    [self refreshUI];
}

- (void)onQuit:(id)sender {
    (void)sender;
    [self stopRefreshTimer];
    [[NSApplication sharedApplication] terminate:nil];
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopRefreshTimer];
}

@end

int host_run_menubar_app(Hub *hub, ScreenHost *sh) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        FcMenubarController *ctrl = [[FcMenubarController alloc] initWithHub:hub screenHost:sh];
        [app setDelegate:ctrl];
        [app run];
        [app setDelegate:nil];
        return 0;
    }
}
