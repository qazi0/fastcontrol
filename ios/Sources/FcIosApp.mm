/*
 * fastcontrol: Native iOS App Shell (UIKit + WKWebView + SPKI TLS + Bonjour + QR + 120 FPS Screen)
 * Single-target iOS app compatible with free Apple ID sideloading (SideStore/AltStore/Sideloadly/Xcode).
 */

#import "FcIosScreenViewController.h"
#import "FcIosSpki.h"
#include "types.h"

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>

#include <arpa/inet.h>
#include <dns_sd.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static NSString * const kFcAppScheme = @"fcapp";

static NSString *normalize_origin_ios(NSString *urlStr) {
    if (urlStr.length == 0) return @"";
    NSURL *u = [NSURL URLWithString:urlStr];
    if (!u || u.scheme.length == 0 || u.host.length == 0) return @"";
    NSString *scheme = u.scheme.lowercaseString;
    NSString *host = u.host.lowercaseString;
    NSInteger p = u.port ? u.port.integerValue : ([scheme isEqualToString:@"https"] ? 443 : 80);
    return [NSString stringWithFormat:@"%@://%@:%ld", scheme, host, (long)p];
}

static NSString *json_encode_ios(id obj, NSString *fallback) {
    if (!obj) return fallback;
    NSData *d = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
    if (!d) return fallback;
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: fallback;
}

static id json_decode_ios(NSString *str) {
    if (str.length == 0) return nil;
    NSData *d = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) return nil;
    return [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
}

/* =========================================================================
 * Bundled web/ Asset Scheme Handler (fcapp://app/...)
 * ========================================================================= */

@interface FcIosWebSchemeHandler : NSObject <WKURLSchemeHandler>
@end

@implementation FcIosWebSchemeHandler
- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    NSURL *url = urlSchemeTask.request.URL;
    NSString *path = url.path;
    if (!path || path.length == 0 || [path isEqualToString:@"/"]) {
        path = @"/index.html";
    }
    const uint8_t *bytes = NULL;
    size_t len = 0u;
    const char *mime = NULL;
    if (!webfs_lookup(path.UTF8String, &bytes, &len, &mime) || !bytes) {
        [urlSchemeTask didFailWithError:[NSError errorWithDomain:NSURLErrorDomain
                                                            code:NSURLErrorFileDoesNotExist
                                                        userInfo:nil]];
        return;
    }
    NSString *mimeStr = mime ? [NSString stringWithUTF8String:mime] : @"application/octet-stream";
    NSDictionary *headers = @{
        @"Content-Type" : mimeStr,
        @"Content-Length" : [NSString stringWithFormat:@"%zu", len],
        @"Cache-Control" : @"no-store",
        @"Access-Control-Allow-Origin" : @"*"
    };
    NSHTTPURLResponse *resp = [[NSHTTPURLResponse alloc] initWithURL:url
                                                          statusCode:200
                                                         HTTPVersion:@"HTTP/1.1"
                                                        headerFields:headers];
    [urlSchemeTask didReceiveResponse:resp];
    [urlSchemeTask didReceiveData:[NSData dataWithBytes:bytes length:len]];
    [urlSchemeTask didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    (void)urlSchemeTask;
}
@end

/* =========================================================================
 * Native Camera QR Scanner For Pairing Links (fastcontrol://pair?...)
 * ========================================================================= */

@interface FcIosQrScannerViewController : UIViewController <AVCaptureMetadataOutputObjectsDelegate>
@property(nonatomic, copy) void (^onQrScanned)(NSString *uri);
@end

@implementation FcIosQrScannerViewController {
    AVCaptureSession *_captureSession;
    AVCaptureVideoPreviewLayer *_previewLayer;
    UILabel *_hintLabel;
    BOOL _delivered;
    BOOL _cameraStarted;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor blackColor];

    UIButtonConfiguration *cancelCfg = [UIButtonConfiguration plainButtonConfiguration];
    cancelCfg.attributedTitle = [[NSAttributedString alloc]
        initWithString:@"Cancel"
            attributes:@{ NSFontAttributeName : [UIFont systemFontOfSize:16.0 weight:UIFontWeightSemibold] }];
    cancelCfg.baseForegroundColor = [UIColor whiteColor];
    cancelCfg.background.backgroundColor = [UIColor colorWithWhite:0.15 alpha:0.85];
    cancelCfg.background.cornerRadius = 10.0;
    cancelCfg.contentInsets = NSDirectionalEdgeInsetsMake(10, 18, 10, 18);
    UIButton *cancelBtn = [UIButton buttonWithConfiguration:cancelCfg primaryAction:nil];
    cancelBtn.translatesAutoresizingMaskIntoConstraints = NO;
    [cancelBtn addTarget:self action:@selector(onCancel) forControlEvents:UIControlEventTouchUpInside];

    _hintLabel = [[UILabel alloc] init];
    _hintLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _hintLabel.text = @"Point Camera At FastControl Pairing QR";
    _hintLabel.textColor = [UIColor whiteColor];
    _hintLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightMedium];
    _hintLabel.textAlignment = NSTextAlignmentCenter;
    _hintLabel.numberOfLines = 2;

    [self.view addSubview:_hintLabel];
    [self.view addSubview:cancelBtn];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [_hintLabel.topAnchor constraintEqualToAnchor:safe.topAnchor constant:24.0],
        [_hintLabel.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:20.0],
        [_hintLabel.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-20.0],
        [cancelBtn.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-24.0],
        [cancelBtn.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
        [cancelBtn.heightAnchor constraintEqualToConstant:44.0],
    ]];

    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (auth == AVAuthorizationStatusAuthorized) {
        [self startCameraCapture];
    } else if (auth == AVAuthorizationStatusNotDetermined) {
        _hintLabel.text = @"Allow Camera Access To Scan Pairing QR";
        __weak FcIosQrScannerViewController *weakSelf = self;
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            dispatch_async(dispatch_get_main_queue(), ^{
                FcIosQrScannerViewController *strong = weakSelf;
                if (!strong) return;
                if (granted) {
                    strong->_hintLabel.text = @"Point Camera At FastControl Pairing QR";
                    [strong startCameraCapture];
                } else {
                    strong->_hintLabel.text = @"Camera Access Denied. Enable Camera In Settings.";
                }
            });
        }];
    } else {
        _hintLabel.text = @"Camera Access Denied. Enable Camera In Settings.";
    }
}

- (void)startCameraCapture {
    if (_cameraStarted || _delivered) return;
    AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    if (!device) {
        _hintLabel.text = @"Camera Unavailable On This Device";
        return;
    }
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:nil];
    if (!input) {
        _hintLabel.text = @"Could Not Open Camera";
        return;
    }
    _captureSession = [[AVCaptureSession alloc] init];
    if (![_captureSession canAddInput:input]) return;
    [_captureSession addInput:input];
    AVCaptureMetadataOutput *output = [[AVCaptureMetadataOutput alloc] init];
    if ([_captureSession canAddOutput:output]) {
        [_captureSession addOutput:output];
        [output setMetadataObjectsDelegate:self queue:dispatch_get_main_queue()];
        output.metadataObjectTypes = @[ AVMetadataObjectTypeQRCode ];
    }
    _previewLayer = [AVCaptureVideoPreviewLayer layerWithSession:_captureSession];
    _previewLayer.videoGravity = AVLayerVideoGravityResizeAspectFill;
    _previewLayer.frame = self.view.bounds;
    [self.view.layer insertSublayer:_previewLayer atIndex:0];
    _cameraStarted = YES;
    AVCaptureSession *sess = _captureSession;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [sess startRunning];
    });
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    _previewLayer.frame = self.view.bounds;
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [_captureSession stopRunning];
}

- (void)onCancel {
    [_captureSession stopRunning];
    [self dismissViewControllerAnimated:YES completion:nil];
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputMetadataObjects:(NSArray<__kindof AVMetadataObject *> *)metadataObjects
       fromConnection:(AVCaptureConnection *)connection {
    (void)output; (void)connection;
    if (_delivered) return;
    for (AVMetadataObject *obj in metadataObjects) {
        if (![obj isKindOfClass:[AVMetadataMachineReadableCodeObject class]]) continue;
        NSString *val = ((AVMetadataMachineReadableCodeObject *)obj).stringValue;
        if (val.length > 0 && [val.lowercaseString hasPrefix:@"fastcontrol://"]) {
            _delivered = YES;
            [_captureSession stopRunning];
            void (^cb)(NSString *) = self.onQrScanned;
            [self dismissViewControllerAnimated:YES completion:^{
                if (cb) cb(val);
            }];
            return;
        }
    }
}
@end

/* =========================================================================
 * Pin Exchange Capture Delegate (/api/pair/exchange)
 * ========================================================================= */

@interface FcIosPinExchangeDelegate : NSObject <NSURLSessionDelegate>
@property(nonatomic, copy) NSString *capturedPeerPin;
@end

@implementation FcIosPinExchangeDelegate
- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        if (trust != NULL) {
            char pin_hex[65];
            if (fc_ios_trust_spki_pin(trust, pin_hex)) {
                self.capturedPeerPin = [NSString stringWithUTF8String:pin_hex];
                completionHandler(NSURLSessionAuthChallengeUseCredential,
                                  [NSURLCredential credentialForTrust:trust]);
                return;
            }
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}
@end

/* =========================================================================
 * Native WebSocket Tracking Entry (Leak-Free 25 s Ping + Hard Cancel)
 * ========================================================================= */

@interface FcIosWsEntry : NSObject {
@public
    NSString *socketId;
    NSURLSessionWebSocketTask *task;
    dispatch_source_t openTimeoutTimer;
    dispatch_source_t pingTimer;
    dispatch_source_t pongTimeoutTimer;
    BOOL opened;
    BOOL pingInFlight;
    std::atomic<bool> closed;
}
- (void)cancelTimers;
@end

@implementation FcIosWsEntry
- (instancetype)init {
    self = [super init];
    if (self) closed.store(false, std::memory_order_relaxed);
    return self;
}
- (void)cancelTimers {
    if (openTimeoutTimer) { dispatch_source_cancel(openTimeoutTimer); openTimeoutTimer = nil; }
    if (pingTimer) { dispatch_source_cancel(pingTimer); pingTimer = nil; }
    if (pongTimeoutTimer) { dispatch_source_cancel(pongTimeoutTimer); pongTimeoutTimer = nil; }
}
- (void)dealloc { [self cancelTimers]; }
@end

/* =========================================================================
 * Bonjour (_fastcontrol._tcp.) Event-Driven Discovery
 * ========================================================================= */

@class FcIosMainViewController;

struct FcIosBonjourCtx {
    __unsafe_unretained FcIosMainViewController *ctrl;
    std::string key;
};

struct FcIosDiscoveredRelay {
    std::string service_name;
    std::string host_target;
    uint16_t port = 0u;
    std::string ip_v4;
    std::string ts_ip;
    std::string fp12;
    std::string txt_host;
    std::string platform;
    bool use_tls = false;
    bool has_screen = false;
    bool has_voice = false;
    uint16_t udp_port = 0u;
    DNSServiceRef resolve_ref = NULL;
    DNSServiceRef addr_ref = NULL;
    FcIosBonjourCtx *resolve_ctx = NULL;
    FcIosBonjourCtx *addr_ctx = NULL;
};

static NSString *build_ios_bridge_user_script(NSString *initJson) {
    NSData *d = [initJson dataUsingEncoding:NSUTF8StringEncoding];
    NSString *b64 = [d base64EncodedStringWithOptions:0];
    return [NSString stringWithFormat:
@"(function(){\n"
"  function b64ToStr(b64) {\n"
"    const bin = atob(b64);\n"
"    const bytes = new Uint8Array(bin.length);\n"
"    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);\n"
"    return new TextDecoder('utf-8').decode(bytes);\n"
"  }\n"
"  function bytesToB64(u8) {\n"
"    let bin = '';\n"
"    const chunk = 0x8000;\n"
"    for (let i = 0; i < u8.length; i += chunk) {\n"
"      bin += String.fromCharCode.apply(null, u8.subarray(i, i + chunk));\n"
"    }\n"
"    return btoa(bin);\n"
"  }\n"
"  const init = JSON.parse(b64ToStr('%@'));\n"
"  let serversJson = JSON.stringify(init.servers || []);\n"
"  let screenPrefsJson = JSON.stringify(init.screenPrefs || { mouseMode: 'trackpad', autoSyncClipboard: true, streamAudio: false, streamAudioAndroid: false });\n"
"  let notifyPrefsJson = JSON.stringify(init.notifyPrefs || { completed: true, attention: true, failed: true });\n"
"  let discoveredJson = JSON.stringify(init.discovered || []);\n"
"  let pendingIntentJson = init.pendingIntent ? JSON.stringify(init.pendingIntent) : '';\n"
"  let screenStateJson = JSON.stringify(init.screenState || { covered: false, phase: 'idle' });\n"
"  function post(msg) { try { window.webkit.messageHandlers.fcNative.postMessage(msg); } catch {} }\n"
"  window.CodexAndroid = {\n"
"    clientPlatform: () => 'ios',\n"
"    screenVersion: () => 2,\n"
"    appVersion: () => init.appVersion || '0.8.4',\n"
"    getServers: () => serversJson,\n"
"    setServers: (j) => { serversJson = String(j || '[]'); post({ op: 'setServers', json: serversJson }); },\n"
"    getScreenPrefs: () => screenPrefsJson,\n"
"    setScreenPrefs: (j) => { screenPrefsJson = String(j || '{}'); post({ op: 'setScreenPrefs', json: screenPrefsJson }); },\n"
"    getScreenState: () => screenStateJson,\n"
"    getDiscoveredRelays: () => discoveredJson,\n"
"    getNotificationPrefs: () => notifyPrefsJson,\n"
"    setNotificationPrefs: (j) => { notifyPrefsJson = String(j || '{}'); post({ op: 'setNotificationPrefs', json: notifyPrefsJson }); },\n"
"    notificationsEnabled: () => false,\n"
"    setNotifications: () => {},\n"
"    consumeLaunchIntent: () => { const cur = pendingIntentJson; pendingIntentJson = ''; return cur; },\n"
"    prepareRelayPairing: (url, token, pin) => { post({ op: 'prepareRelayPairing', url: String(url||''), token: String(token||''), pin: String(pin||'') }); return true; },\n"
"    clearRelayPairing: () => { post({ op: 'clearRelayPairing' }); },\n"
"    openRelaySocket: (id, serverId, base) => { post({ op: 'openRelaySocket', id: String(id), serverId: String(serverId||''), base: String(base||'') }); },\n"
"    sendRelaySocket: (id, text) => { post({ op: 'sendRelaySocket', id: String(id), text: String(text||'') }); },\n"
"    closeRelaySocket: (id) => { post({ op: 'closeRelaySocket', id: String(id) }); },\n"
"    openScreen: (j) => { post({ op: 'openScreen', json: String(j || '{}') }); },\n"
"    scanPairingQr: () => { post({ op: 'scanPairingQr' }); },\n"
"    copy: (text) => { post({ op: 'copy', text: String(text || '') }); },\n"
"    share: (text) => { post({ op: 'share', text: String(text || '') }); },\n"
"    vibrate: (ms) => { post({ op: 'vibrate', ms: Number(ms || 15) }); },\n"
"    setActiveThread: () => {},\n"
"    setRunningServers: () => {}\n"
"  };\n"
"  window.__fcUpdateDiscovered = (b64) => {\n"
"    discoveredJson = b64ToStr(b64);\n"
"    try {\n"
"      const arr = JSON.parse(discoveredJson);\n"
"      if (Array.isArray(arr) && typeof window.onRelayDiscovered === 'function') {\n"
"        for (const item of arr) { if (item.serverId) window.onRelayDiscovered(item); }\n"
"      }\n"
"      if (typeof window.onNearbyComputersChanged === 'function') window.onNearbyComputersChanged(arr);\n"
"    } catch {}\n"
"  };\n"
"  window.__fcDeliverIntent = (b64) => {\n"
"    pendingIntentJson = b64ToStr(b64);\n"
"    if (typeof window.onAndroidIntent === 'function') window.onAndroidIntent();\n"
"  };\n"
"  window.__fcRelaySocketEvent = (b64) => {\n"
"    try {\n"
"      const ev = JSON.parse(b64ToStr(b64));\n"
"      if (typeof window.onRelaySocket === 'function') window.onRelaySocket(ev);\n"
"    } catch {}\n"
"  };\n"
"  window.__fcScreenStateEvent = (b64) => {\n"
"    screenStateJson = b64ToStr(b64);\n"
"    try {\n"
"      const st = JSON.parse(screenStateJson);\n"
"      if (typeof window.onScreenState === 'function') window.onScreenState(st);\n"
"    } catch {}\n"
"  };\n"
"  const origFetch = window.fetch.bind(window);\n"
"  const pendingFetches = new Map();\n"
"  let nextFetchId = 1;\n"
"  window.__fcFetchResolve = (b64) => {\n"
"    let res;\n"
"    try { res = JSON.parse(b64ToStr(b64)); } catch { return; }\n"
"    const slot = pendingFetches.get(res.id);\n"
"    if (!slot) return;\n"
"    pendingFetches.delete(res.id);\n"
"    if (res.error) { slot.reject(new TypeError(res.error)); return; }\n"
"    let bodyBytes = new Uint8Array(0);\n"
"    if (res.bodyBase64) {\n"
"      const bin = atob(res.bodyBase64);\n"
"      bodyBytes = new Uint8Array(bin.length);\n"
"      for (let i = 0; i < bin.length; i++) bodyBytes[i] = bin.charCodeAt(i);\n"
"    }\n"
"    const hdrs = new Headers();\n"
"    if (res.headers && typeof res.headers === 'object') {\n"
"      for (const [k, v] of Object.entries(res.headers)) {\n"
"        try { hdrs.set(k, String(v)); } catch {}\n"
"      }\n"
"    }\n"
"    const st = Number(res.status) || 200;\n"
"    const body = (st === 204 || st === 304) ? null : bodyBytes;\n"
"    slot.resolve(new Response(body, { status: st, statusText: res.statusText || '', headers: hdrs }));\n"
"  };\n"
"  window.fetch = async function(input, initArg) {\n"
"    const isReq = (typeof Request !== 'undefined' && input instanceof Request);\n"
"    const urlStr = isReq ? input.url : String(input || '');\n"
"    if (!/^https?:\\/\\//i.test(urlStr)) return origFetch(input, initArg);\n"
"    const opts = initArg || {};\n"
"    const method = (opts.method || (isReq ? input.method : 'GET') || 'GET').toUpperCase();\n"
"    const hdrObj = {};\n"
"    const srcHdrs = opts.headers || (isReq ? input.headers : null);\n"
"    if (srcHdrs) new Headers(srcHdrs).forEach((v, k) => { hdrObj[k] = v; });\n"
"    let bodyB64 = '';\n"
"    const rawBody = (opts.body !== undefined) ? opts.body : (isReq && method !== 'GET' && method !== 'HEAD' ? await input.clone().arrayBuffer() : null);\n"
"    if (rawBody != null) {\n"
"      if (typeof rawBody === 'string') bodyB64 = bytesToB64(new TextEncoder().encode(rawBody));\n"
"      else if (rawBody instanceof ArrayBuffer) bodyB64 = bytesToB64(new Uint8Array(rawBody));\n"
"      else if (ArrayBuffer.isView(rawBody)) bodyB64 = bytesToB64(new Uint8Array(rawBody.buffer, rawBody.byteOffset, rawBody.byteLength));\n"
"      else if (typeof Blob !== 'undefined' && rawBody instanceof Blob) bodyB64 = bytesToB64(new Uint8Array(await rawBody.arrayBuffer()));\n"
"    }\n"
"    const id = nextFetchId++;\n"
"    return new Promise((resolve, reject) => {\n"
"      if (opts.signal?.aborted) { reject(new DOMException('Aborted', 'AbortError')); return; }\n"
"      pendingFetches.set(id, { resolve, reject });\n"
"      if (opts.signal) {\n"
"        opts.signal.addEventListener('abort', () => {\n"
"          if (pendingFetches.delete(id)) reject(new DOMException('Aborted', 'AbortError'));\n"
"        }, { once: true });\n"
"      }\n"
"      try {\n"
"        window.webkit.messageHandlers.fcFetch.postMessage({\n"
"          id, url: urlStr, method, headers: hdrObj, bodyBase64: bodyB64, pinExchange: !!opts.fcPinExchange\n"
"        });\n"
"      } catch (e) {\n"
"        pendingFetches.delete(id);\n"
"        reject(e);\n"
"      }\n"
"    });\n"
"  };\n"
"})();\n", b64];
}

/* =========================================================================
 * Main ViewController
 * ========================================================================= */

@interface FcIosMainViewController : UIViewController <WKScriptMessageHandler,
                                                       WKNavigationDelegate,
                                                       WKUIDelegate,
                                                       NSURLSessionDelegate,
                                                       NSURLSessionWebSocketDelegate> {
    WKWebView *_webView;
    BOOL _webLoaded;
    NSString *_dataDir;
    NSString *_serversPath;
    NSString *_prefsPath;
    NSString *_notifyPath;

    NSMutableArray<NSDictionary *> *_servers;
    NSMutableDictionary *_screenPrefs;
    NSMutableDictionary *_notifyPrefs;
    NSDictionary *_pendingIntent;
    NSDictionary *_screenState;

    pthread_mutex_t _pinMu;
    NSMutableDictionary<NSString *, NSString *> *_pinsByOrigin;
    NSString *_stagedOrigin;
    NSString *_stagedPin;

    NSURLSession *_netSession;
    NSURLSession *_wsSession;
    NSMutableDictionary<NSString *, FcIosWsEntry *> *_wsTasks;

    dispatch_queue_t _bonjourQueue;
    DNSServiceRef _browseRef;
    std::map<std::string, FcIosDiscoveredRelay *> _discovered;
}
- (void)deliverPairingUrl:(NSURL *)url;
- (void)bonjourServiceChanged:(BOOL)added
                         name:(const char *)name
                      regtype:(const char *)regtype
                       domain:(const char *)domain
                   ifaceIndex:(uint32_t)ifaceIndex;
- (void)bonjourResolvedKey:(const std::string &)key
                ifaceIndex:(uint32_t)ifaceIndex
                hostTarget:(const char *)hostTarget
                      port:(uint16_t)port
                    txtLen:(uint16_t)txtLen
                 txtRecord:(const unsigned char *)txtRecord;
- (void)bonjourSetAddressForKey:(const std::string &)key ip:(const char *)ip;
@end

static void ios_parse_txt(const unsigned char *txt, uint16_t txt_len, FcIosDiscoveredRelay *item) {
    if (!txt || txt_len == 0u || !item) return;
    auto readKey = [&](const char *key) -> std::string {
        uint8_t vlen = 0u;
        const void *val = TXTRecordGetValuePtr(txt_len, txt, key, &vlen);
        if (!val || vlen == 0u) return std::string();
        return std::string((const char *)val, (size_t)vlen);
    };
    item->fp12 = readKey("fp");
    item->txt_host = readKey("host");
    item->ts_ip = readKey("ts");
    std::string plat = readKey("platform");
    if (plat.empty()) plat = readKey("plat");
    item->platform = plat;
    std::string tls = readKey("tls");
    item->use_tls = (tls == "1" || tls == "true");
    std::string scr = readKey("screen");
    item->has_screen = (scr == "1" || scr == "true");
    std::string vc = readKey("voice");
    item->has_voice = (vc == "1" || vc == "true");
    std::string up = readKey("udp_port");
    if (up.empty()) up = readKey("udp");
    if (!up.empty()) {
        long p = std::strtol(up.c_str(), NULL, 10);
        if (p > 0 && p <= 65535) item->udp_port = (uint16_t)p;
    }
}

static void DNSSD_API ios_bonjour_addr_cb(DNSServiceRef sdRef,
                                          DNSServiceFlags flags,
                                          uint32_t ifaceIndex,
                                          DNSServiceErrorType err,
                                          const char *hostname,
                                          const struct sockaddr *address,
                                          uint32_t ttl,
                                          void *context) {
    (void)sdRef; (void)flags; (void)ifaceIndex; (void)hostname; (void)ttl;
    FcIosBonjourCtx *bctx = (FcIosBonjourCtx *)context;
    if (!bctx || err != kDNSServiceErr_NoError || !address || address->sa_family != AF_INET) return;
    const struct sockaddr_in *sin = (const struct sockaddr_in *)address;
    char ip[64];
    if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) return;
    if (std::strncmp(ip, "169.254.", 8u) == 0) return;
    FcIosMainViewController *ctrl = bctx->ctrl;
    std::string keyCopy = bctx->key;
    [ctrl bonjourSetAddressForKey:keyCopy ip:ip];
}

static void DNSSD_API ios_bonjour_resolve_cb(DNSServiceRef sdRef,
                                             DNSServiceFlags flags,
                                             uint32_t ifaceIndex,
                                             DNSServiceErrorType err,
                                             const char *fullname,
                                             const char *hosttarget,
                                             uint16_t port_be,
                                             uint16_t txtLen,
                                             const unsigned char *txtRecord,
                                             void *context) {
    (void)sdRef; (void)flags; (void)fullname;
    FcIosBonjourCtx *bctx = (FcIosBonjourCtx *)context;
    if (!bctx || err != kDNSServiceErr_NoError) return;
    FcIosMainViewController *ctrl = bctx->ctrl;
    std::string keyCopy = bctx->key;
    [ctrl bonjourResolvedKey:keyCopy
                  ifaceIndex:ifaceIndex
                  hostTarget:(hosttarget ? hosttarget : "")
                        port:ntohs(port_be)
                      txtLen:txtLen
                   txtRecord:txtRecord];
}

static void DNSSD_API ios_bonjour_browse_cb(DNSServiceRef sdRef,
                                            DNSServiceFlags flags,
                                            uint32_t ifaceIndex,
                                            DNSServiceErrorType err,
                                            const char *serviceName,
                                            const char *regtype,
                                            const char *replyDomain,
                                            void *context) {
    (void)sdRef;
    FcIosMainViewController *ctrl = (__bridge FcIosMainViewController *)context;
    if (!ctrl || err != kDNSServiceErr_NoError || !serviceName) return;
    BOOL added = (flags & kDNSServiceFlagsAdd) != 0;
    [ctrl bonjourServiceChanged:added
                           name:serviceName
                        regtype:(regtype ? regtype : "_fastcontrol._tcp.")
                         domain:(replyDomain ? replyDomain : "local.")
                     ifaceIndex:ifaceIndex];
}

@implementation FcIosMainViewController

- (instancetype)init {
    self = [super initWithNibName:nil bundle:nil];
    if (self) {
        NSArray<NSString *> *paths = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES);
        NSString *baseDir = paths.firstObject ?: NSTemporaryDirectory();
        _dataDir = [baseDir stringByAppendingPathComponent:@"FastControl"];
        [[NSFileManager defaultManager] createDirectoryAtPath:_dataDir
                                  withIntermediateDirectories:YES
                                                   attributes:nil
                                                        error:nil];
        _serversPath = [_dataDir stringByAppendingPathComponent:@"ios-servers.json"];
        _prefsPath = [_dataDir stringByAppendingPathComponent:@"ios-prefs.json"];
        _notifyPath = [_dataDir stringByAppendingPathComponent:@"ios-notify.json"];

        pthread_mutex_init(&_pinMu, NULL);
        _pinsByOrigin = [NSMutableDictionary dictionary];
        _wsTasks = [NSMutableDictionary dictionary];
        _screenState = @{ @"covered" : @NO, @"phase" : @"idle" };
        _bonjourQueue = dispatch_queue_create("com.fastcontrol.ios.bonjour", DISPATCH_QUEUE_SERIAL);
        _browseRef = NULL;

        [self loadPersistedState];
        [self rebuildPinIndex];

        NSURLSessionConfiguration *scfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        scfg.timeoutIntervalForRequest = 15.0;
        scfg.timeoutIntervalForResource = 60.0;
        scfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        _netSession = [NSURLSession sessionWithConfiguration:scfg delegate:self delegateQueue:nil];

        NSURLSessionConfiguration *wscfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        wscfg.timeoutIntervalForRequest = 86400.0 * 30.0;
        wscfg.timeoutIntervalForResource = 86400.0 * 30.0;
        wscfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        _wsSession = [NSURLSession sessionWithConfiguration:wscfg delegate:self delegateQueue:nil];
    }
    return self;
}

- (void)dealloc {
    [self stopBonjour];
    [self closeAllWebSockets];
    [_wsSession invalidateAndCancel];
    [_netSession invalidateAndCancel];
    pthread_mutex_destroy(&_pinMu);
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (void)loadPersistedState {
    NSString *sraw = [NSString stringWithContentsOfFile:_serversPath encoding:NSUTF8StringEncoding error:nil];
    id sp = json_decode_ios(sraw);
    _servers = [sp isKindOfClass:[NSArray class]]
        ? [NSMutableArray arrayWithArray:(NSArray *)sp]
        : [NSMutableArray array];

#if TARGET_OS_SIMULATOR
    NSString *seedJson = [NSProcessInfo processInfo].environment[@"FC_SIM_SEED_SERVER_JSON"];
    if (seedJson.length > 0) {
        id seeded = json_decode_ios(seedJson);
        if ([seeded isKindOfClass:[NSDictionary class]]) {
            NSString *sid = seeded[@"id"] ?: @"sim-mac";
            NSMutableArray *filtered = [NSMutableArray array];
            for (NSDictionary *e in _servers) {
                if (![e[@"id"] isEqualToString:sid]) [filtered addObject:e];
            }
            [filtered insertObject:seeded atIndex:0];
            _servers = filtered;
            [json_encode_ios(_servers, @"[]") writeToFile:_serversPath
                                               atomically:YES
                                                 encoding:NSUTF8StringEncoding
                                                    error:nil];
        }
    }
#endif

    NSString *praw = [NSString stringWithContentsOfFile:_prefsPath encoding:NSUTF8StringEncoding error:nil];
    id pp = json_decode_ios(praw);
    _screenPrefs = [pp isKindOfClass:[NSDictionary class]]
        ? [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)pp]
        : [NSMutableDictionary dictionaryWithDictionary:@{
            @"mouseMode" : @"trackpad",
            @"autoSyncClipboard" : @YES,
            @"streamAudio" : @NO,
            @"streamAudioAndroid" : @NO
        }];

    NSString *nraw = [NSString stringWithContentsOfFile:_notifyPath encoding:NSUTF8StringEncoding error:nil];
    id np = json_decode_ios(nraw);
    _notifyPrefs = [np isKindOfClass:[NSDictionary class]]
        ? [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)np]
        : [NSMutableDictionary dictionaryWithDictionary:@{
            @"completed" : @YES,
            @"attention" : @YES,
            @"failed" : @YES
        }];
}

- (void)rebuildPinIndex {
    pthread_mutex_lock(&_pinMu);
    [_pinsByOrigin removeAllObjects];
    for (NSDictionary *s in _servers) {
        NSString *pinRaw = [s[@"pin"] isKindOfClass:[NSString class]] ? s[@"pin"] : @"";
        if (pinRaw.length != 64) continue;
        NSString *pin = pinRaw.lowercaseString;
        NSString *u = [s[@"url"] isKindOfClass:[NSString class]] ? s[@"url"] : @"";
        NSString *orig = normalize_origin_ios(u);
        if (orig.length > 0) _pinsByOrigin[orig] = pin;
        NSArray *alts = [s[@"alts"] isKindOfClass:[NSArray class]] ? s[@"alts"] : nil;
        for (id a in alts) {
            if ([a isKindOfClass:[NSString class]]) {
                NSString *ao = normalize_origin_ios((NSString *)a);
                if (ao.length > 0) _pinsByOrigin[ao] = pin;
            }
        }
    }
    pthread_mutex_unlock(&_pinMu);
}

- (WKUserScript *)makeFreshBridgeUserScript {
    NSDictionary *initPayload = @{
        @"appVersion" : [NSString stringWithUTF8String:RELAY_VERSION_STR],
        @"servers" : _servers ?: @[],
        @"screenPrefs" : _screenPrefs ?: @{},
        @"notifyPrefs" : _notifyPrefs ?: @{},
        @"discovered" : [self buildDiscoveredArraySnapshot],
        @"pendingIntent" : _pendingIntent ?: [NSNull null],
        @"screenState" : _screenState ?: @{ @"covered" : @NO, @"phase" : @"idle" }
    };
    _pendingIntent = nil;
    NSString *js = build_ios_bridge_user_script(json_encode_ios(initPayload, @"{}"));
    return [[WKUserScript alloc] initWithSource:js
                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                               forMainFrameOnly:YES];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithRed:0.051 green:0.055 blue:0.071 alpha:1.0];

    WKWebViewConfiguration *wcfg = [[WKWebViewConfiguration alloc] init];
    wcfg.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
    wcfg.allowsInlineMediaPlayback = YES;
    [wcfg setURLSchemeHandler:[[FcIosWebSchemeHandler alloc] init] forURLScheme:kFcAppScheme];

    WKUserContentController *ucc = [[WKUserContentController alloc] init];
    [ucc addUserScript:[self makeFreshBridgeUserScript]];
    [ucc addScriptMessageHandler:self name:@"fcNative"];
    [ucc addScriptMessageHandler:self name:@"fcFetch"];
    wcfg.userContentController = ucc;

    _webView = [[WKWebView alloc] initWithFrame:self.view.bounds configuration:wcfg];
    _webView.translatesAutoresizingMaskIntoConstraints = NO;
    _webView.navigationDelegate = self;
    _webView.UIDelegate = self;
    _webView.opaque = NO;
    _webView.backgroundColor = self.view.backgroundColor;
    _webView.scrollView.backgroundColor = self.view.backgroundColor;
    _webView.scrollView.bounces = NO;
    _webView.scrollView.alwaysBounceVertical = NO;
    _webView.scrollView.alwaysBounceHorizontal = NO;
    _webView.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentAutomatic;
    [self.view addSubview:_webView];

    [NSLayoutConstraint activateConstraints:@[
        [_webView.topAnchor constraintEqualToAnchor:self.view.topAnchor],
        [_webView.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
        [_webView.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [_webView.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
    ]];

    [_webView loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"fcapp://app/index.html"]]];
    [self startBonjour];
}

- (void)evalJsWithB64Fn:(NSString *)fnName jsonObject:(id)obj {
    NSString *json = json_encode_ios(obj, @"{}");
    NSData *d = [json dataUsingEncoding:NSUTF8StringEncoding];
    NSString *b64 = [d base64EncodedStringWithOptions:0];
    NSString *call = [NSString stringWithFormat:@"window.%@ && window.%@('%@');", fnName, fnName, b64];
    if ([NSThread isMainThread]) {
        if (_webView) [_webView evaluateJavaScript:call completionHandler:nil];
        return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_webView) [self->_webView evaluateJavaScript:call completionHandler:nil];
    });
}

- (void)deliverPairingUrl:(NSURL *)url {
    if (!url || ![url.scheme.lowercaseString isEqualToString:@"fastcontrol"]) return;
    if (![url.host.lowercaseString isEqualToString:@"pair"]) return;
    NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
    NSString *pUrl = nil, *pTok = nil, *pName = nil, *pPin = nil, *pAlts = nil, *pPlat = nil;
    for (NSURLQueryItem *q in comps.queryItems) {
        NSString *val = [q.value stringByReplacingOccurrencesOfString:@"+" withString:@" "];
        if ([q.name isEqualToString:@"url"]) pUrl = q.value;
        else if ([q.name isEqualToString:@"t"]) pTok = q.value;
        else if ([q.name isEqualToString:@"name"]) pName = val;
        else if ([q.name isEqualToString:@"pin"]) pPin = q.value;
        else if ([q.name isEqualToString:@"alts"]) pAlts = q.value;
        else if ([q.name isEqualToString:@"platform"]) pPlat = q.value;
    }
    if (pUrl.length == 0 || pTok.length == 0) return;
    NSArray *altsArr = @[];
    if (pAlts.length > 0) {
        id parsed = json_decode_ios(pAlts);
        if ([parsed isKindOfClass:[NSArray class]]) altsArr = (NSArray *)parsed;
    }
    NSMutableDictionary *intent = [NSMutableDictionary dictionaryWithDictionary:@{
        @"type" : @"pair",
        @"url" : pUrl,
        @"token" : pTok,
        @"name" : pName ?: @"",
        @"pin" : pPin ?: @"",
        @"alts" : altsArr
    }];
    if (pPlat.length > 0) intent[@"platform"] = pPlat.lowercaseString;
    if (_webLoaded) {
        [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:intent];
    } else {
        _pendingIntent = intent;
    }
}

/* =========================================================================
 * WKNavigationDelegate & WKUIDelegate
 * ========================================================================= */

- (void)webView:(WKWebView *)webView
decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction
decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    (void)webView;
    NSURL *url = navigationAction.request.URL;
    NSString *scheme = url.scheme.lowercaseString ?: @"";
    if ([scheme isEqualToString:kFcAppScheme]) {
        decisionHandler(WKNavigationActionPolicyAllow);
        return;
    }
    if (([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) &&
        (navigationAction.navigationType == WKNavigationTypeLinkActivated || navigationAction.targetFrame == nil)) {
        [[UIApplication sharedApplication] openURL:url options:@{} completionHandler:nil];
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }
    decisionHandler(WKNavigationActionPolicyCancel);
}

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
    (void)webView; (void)navigation;
    _webLoaded = NO;
    [self closeAllWebSockets];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    (void)webView; (void)navigation;
    _webLoaded = YES;
    [self bonjourNotifyUpdated];
    if (_pendingIntent != nil) {
        NSDictionary *p = _pendingIntent;
        _pendingIntent = nil;
        [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:p];
    }
#if TARGET_OS_SIMULATOR
    NSString *autoOpen = [NSProcessInfo processInfo].environment[@"FC_SIM_AUTO_OPEN_SCREEN"];
    if (autoOpen.length > 0 && _servers.count > 0) {
        NSDictionary *srv = _servers.firstObject;
        NSString *sid = [srv[@"id"] isKindOfClass:[NSString class]] ? srv[@"id"] : @"";
        NSString *base = [srv[@"url"] isKindOfClass:[NSString class]] ? srv[@"url"] : @"";
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2500 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
                           [self handleOpenScreenJson:json_encode_ios(@{ @"server" : sid, @"base" : base }, @"{}")];
                       });
    }
#endif
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    _webLoaded = NO;
    [self closeAllWebSockets];
    if (webView) {
        [self loadPersistedState];
        [self rebuildPinIndex];
        WKUserContentController *ucc = webView.configuration.userContentController;
        [ucc removeAllUserScripts];
        [ucc addUserScript:[self makeFreshBridgeUserScript]];
        if (webView.URL) {
            [webView reload];
        } else {
            [webView loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"fcapp://app/index.html"]]];
        }
    }
}

/* =========================================================================
 * WKScriptMessageHandler (fcNative + fcFetch)
 * ========================================================================= */

- (void)userContentController:(WKUserContentController *)userContentController
      didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)userContentController;
    if (![message.body isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *body = (NSDictionary *)message.body;
    if ([message.name isEqualToString:@"fcFetch"]) {
        [self handleJsFetch:body];
        return;
    }
    if (![message.name isEqualToString:@"fcNative"]) return;
    NSString *op = [body[@"op"] isKindOfClass:[NSString class]] ? body[@"op"] : @"";

    if ([op isEqualToString:@"setServers"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"[]";
        id parsed = json_decode_ios(j);
        if ([parsed isKindOfClass:[NSArray class]]) {
            _servers = [NSMutableArray arrayWithArray:(NSArray *)parsed];
            [j writeToFile:_serversPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [self rebuildPinIndex];
            [self bonjourNotifyUpdated];
        }
    } else if ([op isEqualToString:@"setScreenPrefs"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        id parsed = json_decode_ios(j);
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            _screenPrefs = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)parsed];
            [j writeToFile:_prefsPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
    } else if ([op isEqualToString:@"setNotificationPrefs"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        id parsed = json_decode_ios(j);
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            _notifyPrefs = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)parsed];
            [j writeToFile:_notifyPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
    } else if ([op isEqualToString:@"prepareRelayPairing"]) {
        NSString *urlStr = [body[@"url"] isKindOfClass:[NSString class]] ? body[@"url"] : @"";
        NSString *pin = [body[@"pin"] isKindOfClass:[NSString class]] ? body[@"pin"] : @"";
        pthread_mutex_lock(&_pinMu);
        _stagedOrigin = normalize_origin_ios(urlStr);
        _stagedPin = (pin.length == 64) ? pin.lowercaseString : nil;
        pthread_mutex_unlock(&_pinMu);
    } else if ([op isEqualToString:@"clearRelayPairing"]) {
        pthread_mutex_lock(&_pinMu);
        _stagedOrigin = nil;
        _stagedPin = nil;
        pthread_mutex_unlock(&_pinMu);
    } else if ([op isEqualToString:@"openRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        NSString *serverId = [body[@"serverId"] isKindOfClass:[NSString class]] ? body[@"serverId"] : @"";
        NSString *base = [body[@"base"] isKindOfClass:[NSString class]] ? body[@"base"] : @"";
        [self openNativeWebSocket:sid serverId:serverId base:base];
    } else if ([op isEqualToString:@"sendRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        NSString *text = [body[@"text"] isKindOfClass:[NSString class]] ? body[@"text"] : @"";
        FcIosWsEntry *entry = (sid.length > 0) ? _wsTasks[sid] : nil;
        NSURLSessionWebSocketTask *task = entry ? entry->task : nil;
        if (entry && !entry->closed.load(std::memory_order_acquire) && task) {
            __weak FcIosMainViewController *weakSelf = self;
            __weak FcIosWsEntry *weakEntry = entry;
            [task sendMessage:[[NSURLSessionWebSocketMessage alloc] initWithString:text]
            completionHandler:^(NSError *err) {
                if (!err) return;
                dispatch_async(dispatch_get_main_queue(), ^{
                    FcIosMainViewController *st = weakSelf;
                    FcIosWsEntry *e = weakEntry;
                    if (st && e && !e->closed.load(std::memory_order_acquire) && e->task == task) {
                        [st teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
                    } else {
                        [task cancel];
                    }
                });
            }];
        }
    } else if ([op isEqualToString:@"closeRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        FcIosWsEntry *entry = (sid.length > 0) ? _wsTasks[sid] : nil;
        if (entry) {
            [self teardownWebSocketEntry:entry closeCode:NSURLSessionWebSocketCloseCodeNormalClosure notifyJs:NO];
        }
    } else if ([op isEqualToString:@"openScreen"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        [self handleOpenScreenJson:j];
    } else if ([op isEqualToString:@"scanPairingQr"]) {
        FcIosQrScannerViewController *qr = [[FcIosQrScannerViewController alloc] init];
        qr.modalPresentationStyle = UIModalPresentationFullScreen;
        __weak FcIosMainViewController *weakSelf = self;
        qr.onQrScanned = ^(NSString *uri) {
            NSURL *u = [NSURL URLWithString:uri];
            if (u) [weakSelf deliverPairingUrl:u];
        };
        [self presentViewController:qr animated:YES completion:nil];
    } else if ([op isEqualToString:@"copy"]) {
        NSString *text = [body[@"text"] isKindOfClass:[NSString class]] ? body[@"text"] : @"";
        [UIPasteboard generalPasteboard].string = text;
    } else if ([op isEqualToString:@"share"]) {
        NSString *text = [body[@"text"] isKindOfClass:[NSString class]] ? body[@"text"] : @"";
        if (text.length > 0) {
            UIActivityViewController *avc = [[UIActivityViewController alloc] initWithActivityItems:@[ text ]
                                                                              applicationActivities:nil];
            avc.popoverPresentationController.sourceView = self.view;
            avc.popoverPresentationController.sourceRect = CGRectMake(self.view.bounds.size.width * 0.5,
                                                                      self.view.bounds.size.height * 0.5, 1, 1);
            [self presentViewController:avc animated:YES completion:nil];
        }
    } else if ([op isEqualToString:@"vibrate"]) {
        UIImpactFeedbackGenerator *gen = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
        [gen impactOccurred];
    }
}

/* =========================================================================
 * Pinned HTTP Fetch Bridge
 * ========================================================================= */

- (void)handleJsFetch:(NSDictionary *)reqDict {
    NSNumber *reqId = [reqDict[@"id"] isKindOfClass:[NSNumber class]] ? reqDict[@"id"] : @0;
    NSString *urlStr = [reqDict[@"url"] isKindOfClass:[NSString class]] ? reqDict[@"url"] : @"";
    NSString *method = [reqDict[@"method"] isKindOfClass:[NSString class]] ? reqDict[@"method"] : @"GET";
    NSDictionary *hdrs = [reqDict[@"headers"] isKindOfClass:[NSDictionary class]] ? reqDict[@"headers"] : nil;
    NSString *bodyB64 = [reqDict[@"bodyBase64"] isKindOfClass:[NSString class]] ? reqDict[@"bodyBase64"] : @"";
    BOOL pinExchange = [reqDict[@"pinExchange"] boolValue];

    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) {
        [self evalJsWithB64Fn:@"__fcFetchResolve" jsonObject:@{ @"id" : reqId, @"error" : @"Invalid URL" }];
        return;
    }

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:15.0];
    req.HTTPMethod = method;
    for (NSString *k in hdrs) {
        id v = hdrs[k];
        if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
            [req setValue:(NSString *)v forHTTPHeaderField:k];
        }
    }
    if (bodyB64.length > 0) {
        NSData *bodyData = [[NSData alloc] initWithBase64EncodedString:bodyB64 options:0];
        if (bodyData) req.HTTPBody = bodyData;
    }

    NSURLSession *targetSession = _netSession;
    FcIosPinExchangeDelegate *exDel = nil;
    BOOL oneShot = NO;
    if (pinExchange && [url.path isEqualToString:@"/api/pair/exchange"]) {
        NSURLSessionConfiguration *ecfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        ecfg.timeoutIntervalForRequest = 10.0;
        ecfg.timeoutIntervalForResource = 12.0;
        exDel = [[FcIosPinExchangeDelegate alloc] init];
        targetSession = [NSURLSession sessionWithConfiguration:ecfg delegate:exDel delegateQueue:nil];
        oneShot = YES;
    }

    __weak FcIosMainViewController *weakSelf = self;
    NSURLSessionDataTask *task =
        [targetSession dataTaskWithRequest:req
                         completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                             FcIosMainViewController *strong = weakSelf;
                             if (!strong) return;
                             if (error) {
                                 [strong evalJsWithB64Fn:@"__fcFetchResolve"
                                              jsonObject:@{
                                                  @"id" : reqId,
                                                  @"error" : error.localizedDescription ?: @"Network Error"
                                              }];
                                 return;
                             }
                             NSInteger status = 200;
                             NSMutableDictionary *rh = [NSMutableDictionary dictionary];
                             if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                                 NSHTTPURLResponse *hr = (NSHTTPURLResponse *)response;
                                 status = hr.statusCode;
                                 for (id k in hr.allHeaderFields) {
                                     id v = hr.allHeaderFields[k];
                                     if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
                                         rh[(NSString *)k] = (NSString *)v;
                                     }
                                 }
                             }
                             if (exDel.capturedPeerPin.length == 64) {
                                 rh[@"X-FC-Peer-Pin"] = exDel.capturedPeerPin;
                             }
                             NSString *b64 = data.length > 0 ? [data base64EncodedStringWithOptions:0] : @"";
                             [strong evalJsWithB64Fn:@"__fcFetchResolve"
                                          jsonObject:@{
                                              @"id" : reqId,
                                              @"status" : @(status),
                                              @"statusText" : [NSHTTPURLResponse localizedStringForStatusCode:status] ?: @"",
                                              @"headers" : rh,
                                              @"bodyBase64" : b64
                                          }];
                         }];
    [task resume];
    if (oneShot) [targetSession finishTasksAndInvalidate];
}

/* =========================================================================
 * Pinned WebSocket Bridge
 * ========================================================================= */

- (void)teardownWebSocketEntry:(FcIosWsEntry *)entry
                     closeCode:(NSURLSessionWebSocketCloseCode)closeCode
                      notifyJs:(BOOL)notifyJs {
    if (!entry) return;
    [entry cancelTimers];
    bool wasClosed = entry->closed.exchange(true, std::memory_order_acq_rel);
    entry->pingInFlight = NO;
    NSString *sid = entry->socketId;
    if (sid.length > 0 && _wsTasks[sid] == entry) [_wsTasks removeObjectForKey:sid];
    NSURLSessionWebSocketTask *t = entry->task;
    entry->task = nil;
    if (t) {
        if (closeCode != NSURLSessionWebSocketCloseCodeInvalid) [t cancelWithCloseCode:closeCode reason:nil];
        [t cancel];
    }
    if (notifyJs && !wasClosed && sid.length > 0) {
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent" jsonObject:@{ @"id" : sid, @"event" : @"close" }];
    }
}

- (void)closeAllWebSockets {
    NSArray<FcIosWsEntry *> *entries = _wsTasks.allValues;
    [_wsTasks removeAllObjects];
    for (FcIosWsEntry *e in entries) {
        [self teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeGoingAway notifyJs:NO];
    }
}

- (void)startPingTimerForEntry:(FcIosWsEntry *)entry {
    if (!entry || entry->closed.load(std::memory_order_acquire)) return;
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(25 * NSEC_PER_SEC)),
                              (uint64_t)(25 * NSEC_PER_SEC),
                              (uint64_t)(1 * NSEC_PER_SEC));
    __weak FcIosMainViewController *weakSelf = self;
    __weak FcIosWsEntry *weakEntry = entry;
    dispatch_source_set_event_handler(timer, ^{
        FcIosMainViewController *st = weakSelf;
        FcIosWsEntry *e = weakEntry;
        if (!st || !e || e->closed.load(std::memory_order_acquire) || !e->task) return;
        if (e->pingInFlight) {
            [st teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
            return;
        }
        e->pingInFlight = YES;
        NSURLSessionWebSocketTask *t = e->task;
        [t sendPingWithPongReceiveHandler:^(NSError *err) {
            dispatch_async(dispatch_get_main_queue(), ^{
                FcIosMainViewController *st2 = weakSelf;
                FcIosWsEntry *e2 = weakEntry;
                if (!st2 || !e2 || e2->closed.load(std::memory_order_acquire) || e2->task != t) return;
                e2->pingInFlight = NO;
                if (err) [st2 teardownWebSocketEntry:e2 closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
            });
        }];
    });
    entry->pingTimer = timer;
    dispatch_resume(timer);
}

- (void)openNativeWebSocket:(NSString *)socketId serverId:(NSString *)serverId base:(NSString *)base {
    if (socketId.length == 0) return;
    FcIosWsEntry *existing = _wsTasks[socketId];
    if (existing) {
        [self teardownWebSocketEntry:existing closeCode:NSURLSessionWebSocketCloseCodeNormalClosure notifyJs:NO];
    }
    NSDictionary *srv = nil;
    for (NSDictionary *s in _servers) {
        if ([s[@"id"] isKindOfClass:[NSString class]] && [s[@"id"] isEqualToString:serverId]) {
            srv = s;
            break;
        }
    }
    NSString *token = [srv[@"token"] isKindOfClass:[NSString class]] ? srv[@"token"] : @"";
    NSString *cleanBase = base.length > 0 ? base : ([srv[@"url"] isKindOfClass:[NSString class]] ? srv[@"url"] : @"");
    while ([cleanBase hasSuffix:@"/"]) cleanBase = [cleanBase substringToIndex:cleanBase.length - 1];
    NSString *wsUrlStr = nil;
    if ([cleanBase hasPrefix:@"https://"]) {
        wsUrlStr = [@"wss://" stringByAppendingString:[cleanBase substringFromIndex:8]];
    } else if ([cleanBase hasPrefix:@"http://"]) {
        wsUrlStr = [@"ws://" stringByAppendingString:[cleanBase substringFromIndex:7]];
    } else {
        wsUrlStr = cleanBase;
    }
    NSString *encTok = [token stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLQueryAllowedCharacterSet]] ?: @"";
    NSURL *wsUrl = [NSURL URLWithString:[NSString stringWithFormat:@"%@/ws?t=%@", wsUrlStr, encTok]];
    if (!wsUrl) {
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent" jsonObject:@{ @"id" : socketId, @"event" : @"close" }];
        return;
    }

    NSURLSessionWebSocketTask *task = [_wsSession webSocketTaskWithURL:wsUrl];
    task.taskDescription = socketId;
    FcIosWsEntry *entry = [[FcIosWsEntry alloc] init];
    entry->socketId = socketId;
    entry->task = task;
    _wsTasks[socketId] = entry;
    [task resume];
}

- (void)receiveLoopForEntry:(FcIosWsEntry *)entry {
    if (!entry || entry->closed.load(std::memory_order_acquire) || !entry->task) return;
    NSURLSessionWebSocketTask *t = entry->task;
    __weak FcIosMainViewController *weakSelf = self;
    __weak FcIosWsEntry *weakEntry = entry;
    [t receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage *message, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            FcIosMainViewController *st = weakSelf;
            FcIosWsEntry *e = weakEntry;
            if (!st || !e || e->closed.load(std::memory_order_acquire) || e->task != t) return;
            if (error) {
                [st teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
                return;
            }
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                [st evalJsWithB64Fn:@"__fcRelaySocketEvent"
                         jsonObject:@{ @"id" : e->socketId, @"event" : @"message", @"data" : message.string }];
            }
            [st receiveLoopForEntry:e];
        });
    }];
}

- (void)URLSession:(NSURLSession *)session
     webSocketTask:(NSURLSessionWebSocketTask *)webSocketTask
didOpenWithProtocol:(NSString *)protocol {
    (void)session; (void)protocol;
    NSString *sid = webSocketTask.taskDescription;
    dispatch_async(dispatch_get_main_queue(), ^{
        FcIosWsEntry *e = (sid.length > 0) ? self->_wsTasks[sid] : nil;
        if (!e || e->closed.load(std::memory_order_acquire) || e->task != webSocketTask) {
            [webSocketTask cancel];
            return;
        }
        e->opened = YES;
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent" jsonObject:@{ @"id" : sid, @"event" : @"open" }];
        [self startPingTimerForEntry:e];
        [self receiveLoopForEntry:e];
    });
}

- (void)URLSession:(NSURLSession *)session
     webSocketTask:(NSURLSessionWebSocketTask *)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
            reason:(NSData *)reason {
    (void)session; (void)closeCode; (void)reason;
    NSString *sid = webSocketTask.taskDescription;
    dispatch_async(dispatch_get_main_queue(), ^{
        FcIosWsEntry *e = (sid.length > 0) ? self->_wsTasks[sid] : nil;
        if (e && e->task == webSocketTask) {
            [self teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
        } else {
            [webSocketTask cancel];
        }
    });
}

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
didCompleteWithError:(NSError *)error {
    (void)session; (void)error;
    if ([task isKindOfClass:[NSURLSessionWebSocketTask class]]) {
        NSString *sid = task.taskDescription;
        dispatch_async(dispatch_get_main_queue(), ^{
            FcIosWsEntry *e = (sid.length > 0) ? self->_wsTasks[sid] : nil;
            if (e && e->task == task) {
                [self teardownWebSocketEntry:e closeCode:NSURLSessionWebSocketCloseCodeInvalid notifyJs:YES];
            } else {
                [task cancel];
            }
        });
    }
}

- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        NSURLProtectionSpace *ps = challenge.protectionSpace;
        NSString *host = ps.host.lowercaseString ?: @"";
        NSInteger port = ps.port > 0 ? ps.port : 443;
        NSString *orig = [NSString stringWithFormat:@"https://%@:%ld", host, (long)port];

        pthread_mutex_lock(&_pinMu);
        NSString *pin = _pinsByOrigin[orig];
        if (!pin && _stagedOrigin.length > 0 && [_stagedOrigin isEqualToString:orig] && _stagedPin.length == 64) {
            pin = _stagedPin;
        }
        pthread_mutex_unlock(&_pinMu);

        if (pin.length == 64 && trust != NULL) {
            if (fc_ios_trust_matches_spki_pin(trust, pin.UTF8String)) {
                completionHandler(NSURLSessionAuthChallengeUseCredential,
                                  [NSURLCredential credentialForTrust:trust]);
                return;
            }
            completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
            return;
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

/* =========================================================================
 * Open Native 120 FPS Live Screen
 * ========================================================================= */

- (void)handleOpenScreenJson:(NSString *)jsonStr {
    id parsed = json_decode_ios(jsonStr);
    if (![parsed isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *req = (NSDictionary *)parsed;
    NSString *serverId = [req[@"server"] isKindOfClass:[NSString class]] ? req[@"server"] : @"";
    NSString *base = [req[@"base"] isKindOfClass:[NSString class]] ? req[@"base"] : @"";

    NSDictionary *srv = nil;
    for (NSDictionary *s in _servers) {
        if ([s[@"id"] isKindOfClass:[NSString class]] && [s[@"id"] isEqualToString:serverId]) {
            srv = s;
            break;
        }
    }
    if (!srv) return;

    NSString *effectiveBase = base.length > 0 ? base : ([srv[@"url"] isKindOfClass:[NSString class]] ? srv[@"url"] : @"");
    NSString *token = [srv[@"token"] isKindOfClass:[NSString class]] ? srv[@"token"] : @"";
    NSString *pin = [srv[@"pin"] isKindOfClass:[NSString class]] ? srv[@"pin"] : @"";
    NSString *name = [srv[@"name"] isKindOfClass:[NSString class]] ? srv[@"name"] : @"Computer";
    NSString *platform = [srv[@"platform"] isKindOfClass:[NSString class]] ? srv[@"platform"] : @"";
    if (platform.length == 0 && [req[@"platform"] isKindOfClass:[NSString class]]) platform = req[@"platform"];
    if (effectiveBase.length == 0 || token.length == 0) return;

    BOOL isAndroid = [platform.lowercaseString isEqualToString:@"android"];
    FcIosScreenLaunchConfig *cfg = [[FcIosScreenLaunchConfig alloc] init];
    cfg.serverId = serverId;
    cfg.baseUrl = effectiveBase;
    cfg.token = token;
    cfg.tlsPin = (pin.length == 64) ? pin.lowercaseString : @"";
    cfg.hostName = name;
    cfg.hostPlatform = platform.lowercaseString;
    cfg.dataDir = _dataDir;
    cfg.trackpadMode = ![[_screenPrefs[@"mouseMode"] description] isEqualToString:@"direct"];
    cfg.syncClipboard = (_screenPrefs[@"autoSyncClipboard"] == nil) ? YES : [_screenPrefs[@"autoSyncClipboard"] boolValue];
    cfg.streamAudio = isAndroid ? [_screenPrefs[@"streamAudioAndroid"] boolValue] : [_screenPrefs[@"streamAudio"] boolValue];

    __weak FcIosMainViewController *weakSelf = self;
    FcIosScreenViewController *vc = [[FcIosScreenViewController alloc] initWithConfig:cfg
                                                                        stateCallback:^(BOOL covered, NSString *phase, NSString *err) {
                                                                            FcIosMainViewController *st = weakSelf;
                                                                            if (!st) return;
                                                                            NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:@{
                                                                                @"covered" : @(covered),
                                                                                @"phase" : phase ?: @"idle"
                                                                            }];
                                                                            if (err.length > 0) d[@"error"] = @{ @"message" : err };
                                                                            st->_screenState = d;
                                                                            [st evalJsWithB64Fn:@"__fcScreenStateEvent" jsonObject:d];
                                                                        }];
    [self presentViewController:vc animated:YES completion:nil];
}

/* =========================================================================
 * Bonjour Discovery Implementation
 * ========================================================================= */

- (void)startBonjour {
    dispatch_async(_bonjourQueue, ^{
        if (self->_browseRef != NULL) return;
        DNSServiceErrorType err = DNSServiceBrowse(
            &self->_browseRef, 0, kDNSServiceInterfaceIndexAny,
            "_fastcontrol._tcp", "local.", ios_bonjour_browse_cb, (__bridge void *)self);
        if (err == kDNSServiceErr_NoError && self->_browseRef != NULL) {
            DNSServiceSetDispatchQueue(self->_browseRef, self->_bonjourQueue);
        } else {
            self->_browseRef = NULL;
        }
    });
}

- (void)stopBonjour {
    if (!_bonjourQueue) return;
    dispatch_sync(_bonjourQueue, ^{
        if (self->_browseRef != NULL) {
            DNSServiceRefDeallocate(self->_browseRef);
            self->_browseRef = NULL;
        }
        for (auto &kv : self->_discovered) {
            FcIosDiscoveredRelay *it = kv.second;
            if (it->resolve_ref) DNSServiceRefDeallocate(it->resolve_ref);
            if (it->addr_ref) DNSServiceRefDeallocate(it->addr_ref);
            delete it->resolve_ctx;
            delete it->addr_ctx;
            delete it;
        }
        self->_discovered.clear();
    });
}

- (void)bonjourServiceChanged:(BOOL)added
                         name:(const char *)name
                      regtype:(const char *)regtype
                       domain:(const char *)domain
                   ifaceIndex:(uint32_t)ifaceIndex {
    std::string key = std::string(name) + "|" + std::string(domain);
    if (!added) {
        auto it = _discovered.find(key);
        if (it != _discovered.end()) {
            if (it->second->resolve_ref) DNSServiceRefDeallocate(it->second->resolve_ref);
            if (it->second->addr_ref) DNSServiceRefDeallocate(it->second->addr_ref);
            delete it->second->resolve_ctx;
            delete it->second->addr_ctx;
            delete it->second;
            _discovered.erase(it);
            [self bonjourNotifyUpdated];
        }
        return;
    }
    if (_discovered.find(key) != _discovered.end()) return;
    FcIosDiscoveredRelay *item = new FcIosDiscoveredRelay();
    item->service_name = name;
    _discovered[key] = item;
    FcIosBonjourCtx *bctx = new FcIosBonjourCtx{ self, key };
    item->resolve_ctx = bctx;
    if (DNSServiceResolve(&item->resolve_ref, 0, ifaceIndex, name, regtype, domain,
                          ios_bonjour_resolve_cb, bctx) == kDNSServiceErr_NoError && item->resolve_ref) {
        DNSServiceSetDispatchQueue(item->resolve_ref, _bonjourQueue);
    } else {
        item->resolve_ref = NULL;
        delete bctx;
        item->resolve_ctx = NULL;
    }
}

- (void)bonjourResolvedKey:(const std::string &)key
                ifaceIndex:(uint32_t)ifaceIndex
                hostTarget:(const char *)hostTarget
                      port:(uint16_t)port
                    txtLen:(uint16_t)txtLen
                 txtRecord:(const unsigned char *)txtRecord {
    std::string keyCopy = key;
    auto it = _discovered.find(keyCopy);
    if (it == _discovered.end()) return;
    FcIosDiscoveredRelay *item = it->second;
    item->host_target = hostTarget ? hostTarget : "";
    while (!item->host_target.empty() && item->host_target.back() == '.') item->host_target.pop_back();
    item->port = port;
    ios_parse_txt(txtRecord, txtLen, item);
    if (item->resolve_ref) { DNSServiceRefDeallocate(item->resolve_ref); item->resolve_ref = NULL; }
    delete item->resolve_ctx; item->resolve_ctx = NULL;

    if (!item->host_target.empty() && item->addr_ref == NULL) {
        FcIosBonjourCtx *actx = new FcIosBonjourCtx{ self, keyCopy };
        item->addr_ctx = actx;
        if (DNSServiceGetAddrInfo(&item->addr_ref, 0, ifaceIndex, kDNSServiceProtocol_IPv4,
                                  item->host_target.c_str(), ios_bonjour_addr_cb, actx) == kDNSServiceErr_NoError && item->addr_ref) {
            DNSServiceSetDispatchQueue(item->addr_ref, _bonjourQueue);
        } else {
            item->addr_ref = NULL;
            delete actx;
            item->addr_ctx = NULL;
        }
    }
    [self bonjourNotifyUpdated];
}

- (void)bonjourSetAddressForKey:(const std::string &)key ip:(const char *)ip {
    auto it = _discovered.find(key);
    if (it == _discovered.end()) return;
    it->second->ip_v4 = ip ? ip : "";
    if (it->second->addr_ref) { DNSServiceRefDeallocate(it->second->addr_ref); it->second->addr_ref = NULL; }
    delete it->second->addr_ctx; it->second->addr_ctx = NULL;
    [self bonjourNotifyUpdated];
}

- (NSArray<NSDictionary *> *)buildDiscoveredArraySnapshot {
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
    dispatch_sync(_bonjourQueue, ^{
        for (const auto &kv : self->_discovered) {
            const FcIosDiscoveredRelay *it = kv.second;
            if (it->port == 0u || it->ip_v4.empty()) continue;
            NSString *scheme = it->use_tls ? @"https" : @"http";
            NSString *lanUrl = [NSString stringWithFormat:@"%@://%s:%u", scheme, it->ip_v4.c_str(), (unsigned)it->port];
            NSMutableArray *urls = [NSMutableArray arrayWithObject:lanUrl];
            if (!it->ts_ip.empty()) {
                [urls addObject:[NSString stringWithFormat:@"%@://%s:%u", scheme, it->ts_ip.c_str(), (unsigned)it->port]];
            }
            NSString *name = [NSString stringWithUTF8String:(!it->txt_host.empty() ? it->txt_host.c_str() : it->service_name.c_str())];
            [out addObject:@{
                @"name" : name ?: @"Computer",
                @"url" : lanUrl,
                @"urls" : urls,
                @"tls" : @(it->use_tls),
                @"screen" : @(it->has_screen),
                @"voice" : @(it->has_voice),
                @"platform" : [NSString stringWithUTF8String:it->platform.c_str()] ?: @"",
                @"fp" : [NSString stringWithUTF8String:it->fp12.c_str()] ?: @""
            }];
        }
    });
    return out;
}

- (void)bonjourNotifyUpdated {
    if (!_webLoaded) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSArray *arr = [self buildDiscoveredArraySnapshot];
        [self evalJsWithB64Fn:@"__fcUpdateDiscovered" jsonObject:arr];
    });
}

@end

/* =========================================================================
 * UIApplicationDelegate + Entry Point
 * ========================================================================= */

@interface FcIosAppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) FcIosMainViewController *mainVC;
@end

@implementation FcIosAppDelegate

- (BOOL)application:(UIApplication *)application
didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    (void)application;
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.mainVC = [[FcIosMainViewController alloc] init];
    self.window.rootViewController = self.mainVC;
    [self.window makeKeyAndVisible];

    NSURL *launchUrl = launchOptions[UIApplicationLaunchOptionsURLKey];
    if ([launchUrl isKindOfClass:[NSURL class]]) {
        [self.mainVC deliverPairingUrl:launchUrl];
    }
    return YES;
}

- (BOOL)application:(UIApplication *)app
            openURL:(NSURL *)url
            options:(NSDictionary<UIApplicationOpenURLOptionsKey, id> *)options {
    (void)app; (void)options;
    if (url && self.mainVC) {
        [self.mainVC deliverPairingUrl:url];
        return YES;
    }
    return NO;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([FcIosAppDelegate class]));
    }
}
