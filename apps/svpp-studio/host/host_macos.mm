// =============================================================================
// host_macos.mm — Native Zero-Rust macOS Cocoa + WKWebView Host for SV++.app
// =============================================================================
//
// Implements full Apple HIG & Mac App Store App Sandbox compliance:
//   - Complete native NSMenu bar: SV++ (App), File, Edit (First Responder
//     undo/redo/cut/copy/paste/selectAll for WKWebView inputs), Window
//   - NSApplicationDelegate lifecycle:
//     * `applicationShouldHandleReopen:hasVisibleWindows:` (Dock click restore)
//     * `application:openURLs:` & `application:openFile:` (Finder document open
//       with early-launch queueing until WKWebView finishes loading)
//     * `applicationWillTerminate:` (clean security-scoped URL release)
//   - App Sandbox security-scoped resource management for `NSOpenPanel`
//     (files + folders), `NSSavePanel` (.svppw / .xml / .vcd / .fst), and
//     Finder-opened document URLs.
// =============================================================================

#import <Cocoa/Cocoa.h>
#import <CoreFoundation/CoreFoundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "native_host.hpp"

namespace {

std::mutex g_scope_mu;
NSMutableArray<NSURL*>* g_scoped_file_urls = nil;
NSMutableArray<NSURL*>* g_scoped_folder_urls = nil;
std::atomic<bool> g_host_shutting_down{false};

std::string SafeStdString(NSString* s) {
  if (s == nil) {
    return {};
  }
  const char* p = [s UTF8String];
  return (p != nullptr) ? std::string(p) : std::string{};
}

NSString* LossyUtf8NSString(std::string_view sv) {
  if (sv.empty()) {
    return @"";
  }
  NSString* direct = [[NSString alloc] initWithBytes:sv.data()
                                              length:sv.size()
                                            encoding:NSUTF8StringEncoding];
  if (direct != nil) {
    return direct;
  }
  // Replace invalid UTF-8 byte sequences with U+FFFD so NSString never returns nil.
  std::string sanitized;
  sanitized.reserve(sv.size() + 16u);
  size_t i = 0;
  while (i < sv.size()) {
    const auto b0 = static_cast<unsigned char>(sv[i]);
    if (b0 < 0x80u) {
      sanitized.push_back(static_cast<char>(b0));
      ++i;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < sv.size() &&
               (static_cast<unsigned char>(sv[i + 1u]) & 0xC0u) == 0x80u && b0 >= 0xC2u) {
      sanitized.append(sv.data() + i, 2u);
      i += 2u;
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < sv.size() &&
               (static_cast<unsigned char>(sv[i + 1u]) & 0xC0u) == 0x80u &&
               (static_cast<unsigned char>(sv[i + 2u]) & 0xC0u) == 0x80u) {
      sanitized.append(sv.data() + i, 3u);
      i += 3u;
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < sv.size() &&
               (static_cast<unsigned char>(sv[i + 1u]) & 0xC0u) == 0x80u &&
               (static_cast<unsigned char>(sv[i + 2u]) & 0xC0u) == 0x80u &&
               (static_cast<unsigned char>(sv[i + 3u]) & 0xC0u) == 0x80u && b0 <= 0xF4u) {
      sanitized.append(sv.data() + i, 4u);
      i += 4u;
    } else {
      sanitized.append("\xEF\xBF\xBD", 3u);
      ++i;
    }
  }
  return [[NSString alloc] initWithBytes:sanitized.data()
                                  length:sanitized.size()
                                encoding:NSUTF8StringEncoding];
}

void TrackSecurityScopedUrl(NSURL* url, BOOL isFolder) {
  if (url == nil) {
    return;
  }
  const BOOL granted = [url startAccessingSecurityScopedResource];
  if (!granted) {
    return;
  }
  const std::scoped_lock lk(g_scope_mu);
  if (g_scoped_file_urls == nil) {
    g_scoped_file_urls = [[NSMutableArray alloc] init];
  }
  if (g_scoped_folder_urls == nil) {
    g_scoped_folder_urls = [[NSMutableArray alloc] init];
  }
  NSMutableArray<NSURL*>* target = isFolder ? g_scoped_folder_urls : g_scoped_file_urls;
  NSString* newPath = [url path];
  for (NSURL* existing in target) {
    if (newPath != nil && [[existing path] isEqualToString:newPath]) {
      // Already tracked; balance the redundant start call immediately.
      [url stopAccessingSecurityScopedResource];
      return;
    }
  }
  [target addObject:url];
}

void ReleaseFolderSecurityScopedUrls() {
  const std::scoped_lock lk(g_scope_mu);
  if (g_scoped_folder_urls == nil) {
    return;
  }
  for (NSURL* url in g_scoped_folder_urls) {
    [url stopAccessingSecurityScopedResource];
  }
  [g_scoped_folder_urls removeAllObjects];
}

NSArray<UTType*>* BuildAllowedContentTypes(const std::vector<std::string>& exts) {
  NSMutableArray<UTType*>* types = [[NSMutableArray alloc] init];
  for (const std::string& ext : exts) {
    if (ext.empty()) {
      continue;
    }
    NSString* nsExt = [NSString stringWithUTF8String:ext.c_str()];
    UTType* ut = [UTType typeWithFilenameExtension:nsExt];
    if (ut != nil) {
      [types addObject:ut];
    }
  }
  return types;
}

NSString* EscapeJsSingleQuoted(NSString* input) {
  if (input == nil) {
    return @"";
  }
  NSString* s = [input stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
  s = [s stringByReplacingOccurrencesOfString:@"'" withString:@"\\'"];
  s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@"\\n"];
  s = [s stringByReplacingOccurrencesOfString:@"\r" withString:@"\\r"];
  return s;
}

BOOL IsSupportedDocumentExtension(NSString* path) {
  if (path == nil || [path length] == 0) {
    return NO;
  }
  NSString* ext = [[path pathExtension] lowercaseString];
  static NSSet<NSString*>* supported = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    supported = [NSSet setWithObjects:@"sv", @"svh", @"v", @"vh", @"vcd", @"fst", @"svppw", nil];
  });
  return [supported containsObject:ext];
}

NSString* GuessMimeTypeForPath(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (ext == ".html") {
    return @"text/html; charset=utf-8";
  }
  if (ext == ".js" || ext == ".mjs") {
    return @"application/javascript; charset=utf-8";
  }
  if (ext == ".css") {
    return @"text/css; charset=utf-8";
  }
  if (ext == ".svg") {
    return @"image/svg+xml";
  }
  if (ext == ".png") {
    return @"image/png";
  }
  if (ext == ".jpg" || ext == ".jpeg") {
    return @"image/jpeg";
  }
  if (ext == ".ico") {
    return @"image/x-icon";
  }
  if (ext == ".json" || ext == ".map") {
    return @"application/json; charset=utf-8";
  }
  if (ext == ".wasm") {
    return @"application/wasm";
  }
  if (ext == ".woff2") {
    return @"font/woff2";
  }
  if (ext == ".ttf") {
    return @"font/ttf";
  }
  return @"application/octet-stream";
}

struct InProcessBridgeState {
  std::shared_ptr<svpp::studio::StudioController> controller;
  std::atomic<bool> alive{true};
  std::atomic<bool> event_running{false};
  std::atomic<uint32_t> inflight_rpcs{0};
  std::thread event_thread;

  void StopEventPump() {
    event_running.store(false, std::memory_order_release);
    if (controller != nullptr) {
      controller->NotifyEventWaiters();
    }
    if (event_thread.joinable()) {
      event_thread.join();
    }
  }

  void Shutdown() {
    g_host_shutting_down.store(true, std::memory_order_release);
    alive.store(false, std::memory_order_release);
    if ([NSThread isMainThread] && [NSApp modalWindow] != nil) {
      [NSApp abortModal];
    }
    StopEventPump();
    // Pump the main runloop briefly rather than sleeping so any queued
    // dispatch_sync(main_queue) picker blocks drain cleanly without deadlocking.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (inflight_rpcs.load(std::memory_order_acquire) > 0u &&
           std::chrono::steady_clock::now() < deadline) {
      if ([NSThread isMainThread]) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
  }
};

}  // namespace

@interface SvppAssetSchemeHandler : NSObject <WKURLSchemeHandler>
- (instancetype)initWithDistDir:(std::filesystem::path)distDir;
@end

@implementation SvppAssetSchemeHandler {
  std::filesystem::path _canonDistDir;
}

- (instancetype)initWithDistDir:(std::filesystem::path)distDir {
  self = [super init];
  if (self != nil) {
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(distDir, ec);
    _canonDistDir = (!ec && !canon.empty()) ? std::move(canon) : std::move(distDir);
  }
  return self;
}

- (void)webView:(WKWebView*)webView startURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
  (void)webView;
  NSURLRequest* req = [urlSchemeTask request];
  NSURL* reqUrl = [req URL];
  NSString* httpMethod = [[req HTTPMethod] uppercaseString];
  const BOOL isHead = [httpMethod isEqualToString:@"HEAD"];

  auto sendSimple = ^(NSInteger status, NSString* mime, NSData* body, BOOL omitBody) {
    NSDictionary<NSString*, NSString*>* headers = @{
      @"Content-Type" : mime,
      @"Content-Length" : [NSString stringWithFormat:@"%lu", (unsigned long)[body length]],
      @"Cache-Control" : @"no-cache",
      @"Access-Control-Allow-Origin" : @"*",
    };
    NSURL* safeUrl = (reqUrl != nil) ? reqUrl : [NSURL URLWithString:@"svpp://app/"];
    NSHTTPURLResponse* resp = [[NSHTTPURLResponse alloc] initWithURL:safeUrl
                                                          statusCode:status
                                                         HTTPVersion:@"HTTP/1.1"
                                                        headerFields:headers];
    [urlSchemeTask didReceiveResponse:resp];
    if (!omitBody && [body length] > 0) {
      [urlSchemeTask didReceiveData:body];
    }
    [urlSchemeTask didFinish];
  };

  if (reqUrl == nil || ![[reqUrl host] isEqualToString:@"app"]) {
    sendSimple(403, @"text/plain; charset=utf-8",
               [@"forbidden" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }
  if (httpMethod != nil && ![httpMethod isEqualToString:@"GET"] && !isHead) {
    sendSimple(405, @"text/plain; charset=utf-8",
               [@"method not allowed" dataUsingEncoding:NSUTF8StringEncoding], NO);
    return;
  }

  NSString* nsPath = [reqUrl path];
  if (nsPath != nil && [nsPath rangeOfString:@"\0"].location != NSNotFound) {
    sendSimple(403, @"text/plain; charset=utf-8",
               [@"forbidden" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }
  const std::string rawPath = SafeStdString(nsPath);
  std::string rel = (rawPath.empty() || rawPath == "/")
                        ? "index.html"
                        : (rawPath.front() == '/' ? rawPath.substr(1) : rawPath);

  if (rel.empty() || rel.front() == '/' || rel.find("..") != std::string::npos ||
      rel.find('\\') != std::string::npos || !std::filesystem::path(rel).is_relative()) {
    sendSimple(403, @"text/plain; charset=utf-8",
               [@"forbidden" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }

  std::error_code ec;
  const std::filesystem::path canon = std::filesystem::canonical(_canonDistDir / rel, ec);
  if (ec || !std::filesystem::is_regular_file(canon, ec)) {
    sendSimple(404, @"text/plain; charset=utf-8",
               [@"not found" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }
  // Enforce canonical containment (prevents symlink escape outside _canonDistDir).
  const std::filesystem::path relBack = canon.lexically_relative(_canonDistDir);
  if (relBack.empty() || relBack.is_absolute() || *relBack.begin() == "..") {
    sendSimple(403, @"text/plain; charset=utf-8",
               [@"forbidden" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }

  NSString* nsFile = LossyUtf8NSString(canon.string());
  NSError* readErr = nil;
  NSData* data = [NSData dataWithContentsOfFile:nsFile options:0 error:&readErr];
  if (data == nil || readErr != nil) {
    sendSimple(404, @"text/plain; charset=utf-8",
               [@"not found" dataUsingEncoding:NSUTF8StringEncoding], isHead);
    return;
  }
  sendSimple(200, GuessMimeTypeForPath(canon), data, isHead);
}

- (void)webView:(WKWebView*)webView stopURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
  (void)webView;
  (void)urlSchemeTask;
}

@end

@interface SvppAppDelegate
    : NSObject <NSApplicationDelegate, NSWindowDelegate, WKNavigationDelegate, WKUIDelegate,
                WKScriptMessageHandler, WKScriptMessageHandlerWithReply>
@property(nonatomic, strong) NSWindow* mainWindow;
@property(nonatomic, strong) WKWebView* webView;
@property(nonatomic, copy) NSString* initialUrl;
@property(nonatomic, copy) NSString* windowTitle;
@property(nonatomic, assign) BOOL webViewReady;
@property(nonatomic, strong) NSMutableArray<NSString*>* pendingOpenPaths;

- (instancetype)initWithUrl:(NSString*)url
                      title:(NSString*)title
                  callbacks:(svpp::studio::NativeHostCallbacks)cbs;
- (void)ensureMainWindowVisible;
- (void)detachWebView;
- (void)startInProcessEventPump;
- (void)shutdownBridge;
- (void)pushEventToWebView:(NSString*)eventName dataJson:(NSString*)dataJson;
- (void)installMainMenu;
- (void)dispatchOrQueuePath:(NSString*)path;
- (void)processOpenPath:(NSString*)path;
- (void)notifyWebViewWorkspaceChanged:(NSString*)kind path:(NSString*)path;
- (void)handleMenuOpenFile:(id)sender;
- (void)handleMenuOpenFolder:(id)sender;
- (void)handleMenuSaveLayout:(id)sender;
- (void)handleMenuShowShortcuts:(id)sender;
- (void)handleMenuShowCommandPalette:(id)sender;
@end

@implementation SvppAppDelegate {
  svpp::studio::NativeHostCallbacks _callbacks;
  std::shared_ptr<InProcessBridgeState> _bridgeState;
}

- (instancetype)initWithUrl:(NSString*)url
                      title:(NSString*)title
                  callbacks:(svpp::studio::NativeHostCallbacks)cbs {
  self = [super init];
  if (self != nil) {
    _initialUrl = [url copy];
    _windowTitle = [title copy];
    _webViewReady = NO;
    _pendingOpenPaths = [[NSMutableArray alloc] init];
    _callbacks = std::move(cbs);
    if (_callbacks.in_process_controller != nullptr) {
      _bridgeState = std::make_shared<InProcessBridgeState>();
      _bridgeState->controller = _callbacks.in_process_controller;
    }
  }
  return self;
}

- (void)installMainMenu {
  NSApplication* app = [NSApplication sharedApplication];
  NSMenu* menubar = [[NSMenu alloc] init];

  // 1. SV++ Application Menu (Apple HIG / Guideline 4.0)
  NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
  NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"SV++"];
  [appMenu addItemWithTitle:@"About SV++"
                     action:@selector(orderFrontStandardAboutPanel:)
              keyEquivalent:@""];
  [appMenu addItem:[NSMenuItem separatorItem]];
  NSMenuItem* hideItem = [appMenu addItemWithTitle:@"Hide SV++"
                                            action:@selector(hide:)
                                     keyEquivalent:@"h"];
  [hideItem setTarget:app];
  NSMenuItem* hideOthersItem = [appMenu addItemWithTitle:@"Hide Others"
                                                  action:@selector(hideOtherApplications:)
                                           keyEquivalent:@"h"];
  [hideOthersItem setKeyEquivalentModifierMask:(NSEventModifierFlagOption |
                                                NSEventModifierFlagCommand)];
  [hideOthersItem setTarget:app];
  NSMenuItem* showAllItem = [appMenu addItemWithTitle:@"Show All"
                                               action:@selector(unhideAllApplications:)
                                        keyEquivalent:@""];
  [showAllItem setTarget:app];
  [appMenu addItem:[NSMenuItem separatorItem]];
  NSMenuItem* quitItem = [appMenu addItemWithTitle:@"Quit SV++"
                                            action:@selector(terminate:)
                                     keyEquivalent:@"q"];
  [quitItem setTarget:app];
  [appMenuItem setSubmenu:appMenu];
  [menubar addItem:appMenuItem];

  // 2. File Menu
  NSMenuItem* fileMenuItem = [[NSMenuItem alloc] init];
  NSMenu* fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
  NSMenuItem* openFileItem = [fileMenu addItemWithTitle:@"Open File…"
                                                 action:@selector(handleMenuOpenFile:)
                                          keyEquivalent:@"o"];
  [openFileItem setTarget:self];
  NSMenuItem* openFolderItem = [fileMenu addItemWithTitle:@"Open Folder…"
                                                   action:@selector(handleMenuOpenFolder:)
                                            keyEquivalent:@"O"];
  [openFolderItem setKeyEquivalentModifierMask:(NSEventModifierFlagShift |
                                                NSEventModifierFlagCommand)];
  [openFolderItem setTarget:self];
  NSMenuItem* saveLayoutItem = [fileMenu addItemWithTitle:@"Save Layout…"
                                                   action:@selector(handleMenuSaveLayout:)
                                            keyEquivalent:@"s"];
  [saveLayoutItem setTarget:self];
  [fileMenu addItem:[NSMenuItem separatorItem]];
  [fileMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
  [fileMenuItem setSubmenu:fileMenu];
  [menubar addItem:fileMenuItem];

  // 3. Edit Menu (wired to First Responder selectors for native WKWebView editing)
  NSMenuItem* editMenuItem = [[NSMenuItem alloc] init];
  NSMenu* editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
  [editMenu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
  NSMenuItem* redoItem = [editMenu addItemWithTitle:@"Redo"
                                             action:@selector(redo:)
                                      keyEquivalent:@"Z"];
  [redoItem setKeyEquivalentModifierMask:(NSEventModifierFlagShift | NSEventModifierFlagCommand)];
  [editMenu addItem:[NSMenuItem separatorItem]];
  [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
  [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
  [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
  [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
  [editMenuItem setSubmenu:editMenu];
  [menubar addItem:editMenuItem];

  // 4. View Menu (Apple HIG standard native Full Screen)
  NSMenuItem* viewMenuItem = [[NSMenuItem alloc] init];
  NSMenu* viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
  NSMenuItem* fullScreenItem = [viewMenu addItemWithTitle:@"Enter Full Screen"
                                                   action:@selector(toggleFullScreen:)
                                            keyEquivalent:@"f"];
  [fullScreenItem setKeyEquivalentModifierMask:(NSEventModifierFlagControl |
                                                NSEventModifierFlagCommand)];
  [viewMenuItem setSubmenu:viewMenu];
  [menubar addItem:viewMenuItem];

  // 5. Window Menu
  NSMenuItem* windowMenuItem = [[NSMenuItem alloc] init];
  NSMenu* windowMenu = [[NSMenu alloc] initWithTitle:@"Window"];
  [windowMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
  [windowMenu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
  [windowMenu addItem:[NSMenuItem separatorItem]];
  NSMenuItem* frontItem = [windowMenu addItemWithTitle:@"Bring All to Front"
                                                action:@selector(arrangeInFront:)
                                         keyEquivalent:@""];
  [frontItem setTarget:app];
  [windowMenuItem setSubmenu:windowMenu];
  [menubar addItem:windowMenuItem];

  // 6. Help Menu (Apple HIG standard)
  NSMenuItem* helpMenuItem = [[NSMenuItem alloc] init];
  NSMenu* helpMenu = [[NSMenu alloc] initWithTitle:@"Help"];
  NSMenuItem* paletteItem = [helpMenu addItemWithTitle:@"Command Palette…"
                                                action:@selector(handleMenuShowCommandPalette:)
                                         keyEquivalent:@"k"];
  [paletteItem setTarget:self];
  NSMenuItem* shortcutsItem = [helpMenu addItemWithTitle:@"Keyboard Shortcuts"
                                                  action:@selector(handleMenuShowShortcuts:)
                                           keyEquivalent:@"/"];
  [shortcutsItem setKeyEquivalentModifierMask:NSEventModifierFlagCommand];
  [shortcutsItem setTarget:self];
  [helpMenuItem setSubmenu:helpMenu];
  [menubar addItem:helpMenuItem];

  [app setMainMenu:menubar];
  [app setWindowsMenu:windowMenu];
  [app setHelpMenu:helpMenu];
}

- (void)syncFullscreenStateToWebView:(BOOL)isFullScreen {
  if (self.webView == nil) {
    return;
  }
  NSString* flag = isFullScreen ? @"true" : @"false";
  NSString* js = [NSString
      stringWithFormat:
          @"document.documentElement.dataset.platform = 'macos';"
           "document.documentElement.dataset.fullscreen = '%@';"
           "window.dispatchEvent(new CustomEvent('svpp:native-fullscreen', { detail: { fullscreen: %@ } }));"
           "window.dispatchEvent(new Event('resize'));",
          flag, flag];
  [self.webView evaluateJavaScript:js completionHandler:nil];
}

- (void)ensureMainWindowVisible {
  if (self.mainWindow == nil) {
    NSRect frame = NSMakeRect(0, 0, 1440, 900);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                              NSWindowStyleMaskFullSizeContentView;
    NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    [window setTitle:self.windowTitle];
    [window setTitleVisibility:NSWindowTitleHidden];
    [window setTitlebarAppearsTransparent:YES];
    [window setMovableByWindowBackground:NO];
    [window setMinSize:NSMakeSize(960, 600)];
    [window setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];
    [window setReleasedWhenClosed:NO];
    [window setDelegate:self];
    [window center];

    WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
    WKUserContentController* ucc = [[WKUserContentController alloc] init];
    const BOOL inProcessBridge = (_bridgeState != nullptr && _bridgeState->controller != nullptr);
    NSString* initJs =
        inProcessBridge
            ? @"window.__SVPP_NATIVE_MACOS__ = true;"
               "window.__SVPP_IN_PROCESS_BRIDGE__ = true;"
               "window.__svppPendingEvents = [];"
               "window.__svppDispatchEvent = function(n, d) {"
               "  if (window.__svppPendingEvents.length < 256) {"
               "    window.__svppPendingEvents.push([n, d]);"
               "  }"
               "};"
               "document.documentElement.dataset.platform = 'macos';"
               "document.documentElement.dataset.fullscreen = 'false';"
            : @"window.__SVPP_NATIVE_MACOS__ = true;"
               "document.documentElement.dataset.platform = 'macos';"
               "document.documentElement.dataset.fullscreen = 'false';";
    WKUserScript* initScript =
        [[WKUserScript alloc] initWithSource:initJs
                               injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                            forMainFrameOnly:YES];
    [ucc addUserScript:initScript];
    [ucc addScriptMessageHandler:self name:@"svppWindow"];
    if (inProcessBridge) {
      SvppAssetSchemeHandler* schemeHandler =
          [[SvppAssetSchemeHandler alloc] initWithDistDir:_callbacks.in_process_dist_dir];
      [config setURLSchemeHandler:schemeHandler forURLScheme:@"svpp"];
      [ucc addScriptMessageHandlerWithReply:self
                               contentWorld:[WKContentWorld pageWorld]
                                       name:@"svppRpc"];
    }
    [config setUserContentController:ucc];
    WKWebView* webview = [[WKWebView alloc] initWithFrame:frame configuration:config];
    [webview setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
    [webview setNavigationDelegate:self];
    [webview setUIDelegate:self];

    self.webViewReady = NO;
    NSURL* nsUrl = [NSURL URLWithString:self.initialUrl];
    [webview loadRequest:[NSURLRequest requestWithURL:nsUrl]];

    [window setContentView:webview];
    self.mainWindow = window;
    self.webView = webview;
  }

  if ([self.mainWindow isMiniaturized]) {
    [self.mainWindow deminiaturize:nil];
  }
  [self.mainWindow makeKeyAndOrderFront:nil];
  [[NSApplication sharedApplication] activateIgnoringOtherApps:YES];
}

- (NSApplicationPresentationOptions)window:(NSWindow*)window
      willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)proposedOptions {
  (void)window;
  (void)proposedOptions;
  return (NSApplicationPresentationFullScreen | NSApplicationPresentationAutoHideMenuBar |
          NSApplicationPresentationAutoHideDock);
}

- (void)windowWillEnterFullScreen:(NSNotification*)notification {
  (void)notification;
  [self syncFullscreenStateToWebView:YES];
}

- (void)windowDidEnterFullScreen:(NSNotification*)notification {
  (void)notification;
  [self syncFullscreenStateToWebView:YES];
}

- (void)windowWillExitFullScreen:(NSNotification*)notification {
  (void)notification;
  [self syncFullscreenStateToWebView:NO];
}

- (void)windowDidExitFullScreen:(NSNotification*)notification {
  (void)notification;
  [self syncFullscreenStateToWebView:NO];
}

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message {
  (void)userContentController;
  if (![[message name] isEqualToString:@"svppWindow"] || self.mainWindow == nil) {
    return;
  }
  id body = [message body];
  NSString* action = nil;
  if ([body isKindOfClass:[NSDictionary class]]) {
    id raw = [(NSDictionary*)body objectForKey:@"action"];
    if ([raw isKindOfClass:[NSString class]]) {
      action = (NSString*)raw;
    }
  } else if ([body isKindOfClass:[NSString class]]) {
    action = (NSString*)body;
  }
  if ([action isEqualToString:@"startDragging"]) {
    const BOOL isFullScreen = (([self.mainWindow styleMask] & NSWindowStyleMaskFullScreen) != 0);
    NSEvent* ev = [NSApp currentEvent];
    if (!isFullScreen && ev != nil && [ev type] == NSEventTypeLeftMouseDown) {
      [self.mainWindow performWindowDragWithEvent:ev];
    }
  } else if ([action isEqualToString:@"toggleZoom"]) {
    [self.mainWindow performZoom:nil];
  } else if ([action isEqualToString:@"toggleFullScreen"]) {
    [self.mainWindow toggleFullScreen:nil];
  }
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  (void)notification;
  [self installMainMenu];
  [self ensureMainWindowVisible];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
  (void)sender;
  return NO;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
  (void)sender;
  if (!flag) {
    [self ensureMainWindowVisible];
  }
  return YES;
}

- (void)pushEventToWebView:(NSString*)eventName dataJson:(NSString*)dataJson {
  if (self.webView == nil || !self.webViewReady || eventName == nil || dataJson == nil) {
    return;
  }
  [self.webView
      callAsyncJavaScript:
          @"if (typeof window.__svppDispatchEvent === 'function') { window.__svppDispatchEvent(name, data); }"
                arguments:@{@"name" : eventName, @"data" : dataJson}
                  inFrame:nil
           inContentWorld:[WKContentWorld pageWorld]
        completionHandler:nil];
}

- (void)startInProcessEventPump {
  if (!_bridgeState || _bridgeState->controller == nullptr) {
    return;
  }
  _bridgeState->StopEventPump();
  _bridgeState->event_running.store(true, std::memory_order_release);
  std::shared_ptr<InProcessBridgeState> state = _bridgeState;
  __weak SvppAppDelegate* weakSelf = self;
  state->event_thread = std::thread([state, weakSelf]() {
    uint64_t last_id = state->controller->LatestEventId();
    while (state->event_running.load(std::memory_order_acquire) &&
           state->alive.load(std::memory_order_acquire)) {
      const auto events = state->controller->WaitForEvents(last_id, state->event_running,
                                                           std::chrono::milliseconds(150));
      if (!state->event_running.load(std::memory_order_acquire) ||
          !state->alive.load(std::memory_order_acquire)) {
        break;
      }
      for (const svpp::studio::StudioEvent& ev : events) {
        if (ev.id > last_id) {
          last_id = ev.id;
        }
        std::string ev_name = ev.event;
        std::string ev_json = ev.data_json;
        dispatch_async(dispatch_get_main_queue(), ^{
          SvppAppDelegate* strongSelf = weakSelf;
          if (strongSelf == nil || !strongSelf.webViewReady || strongSelf.webView == nil) {
            return;
          }
          NSString* nsName = LossyUtf8NSString(ev_name);
          NSString* nsData = LossyUtf8NSString(ev_json);
          [strongSelf pushEventToWebView:nsName dataJson:nsData];
        });
      }
    }
  });
}

- (void)userContentController:(WKUserContentController*)userContentController
      didReceiveScriptMessage:(WKScriptMessage*)message
                 replyHandler:(void (^)(id _Nullable reply, NSString* _Nullable errorMessage))
                                  replyHandler {
  (void)userContentController;
  if (![[message name] isEqualToString:@"svppRpc"]) {
    replyHandler(nil, @"unknown message handler");
    return;
  }
  if (!_bridgeState || !_bridgeState->alive.load(std::memory_order_acquire) ||
      _bridgeState->controller == nullptr) {
    replyHandler(nil, @"in-process bridge unavailable");
    return;
  }
  id body = [message body];
  if (![body isKindOfClass:[NSDictionary class]]) {
    replyHandler(nil, @"expected dictionary payload for svppRpc");
    return;
  }
  NSDictionary* dict = (NSDictionary*)body;
  NSString* nsKind = [dict[@"kind"] isKindOfClass:[NSString class]] ? dict[@"kind"] : @"rpc";
  NSString* nsMethod = [dict[@"method"] isKindOfClass:[NSString class]] ? dict[@"method"] : @"";
  NSString* nsArgs =
      [dict[@"argsJson"] isKindOfClass:[NSString class]] ? dict[@"argsJson"] : @"{}";
  NSString* nsEndpoint =
      [dict[@"endpoint"] isKindOfClass:[NSString class]] ? dict[@"endpoint"] : @"";
  NSString* nsBodyJson =
      [dict[@"bodyJson"] isKindOfClass:[NSString class]] ? dict[@"bodyJson"] : @"";

  const std::string kind = SafeStdString(nsKind);
  const std::string method = SafeStdString(nsMethod);
  const std::string args_json = SafeStdString(nsArgs);
  const std::string endpoint = SafeStdString(nsEndpoint);
  const std::string body_json = SafeStdString(nsBodyJson);

  std::shared_ptr<InProcessBridgeState> state = _bridgeState;
  state->inflight_rpcs.fetch_add(1u, std::memory_order_acq_rel);

  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    struct InflightGuard {
      std::shared_ptr<InProcessBridgeState> st;
      ~InflightGuard() { st->inflight_rpcs.fetch_sub(1u, std::memory_order_acq_rel); }
    } guard{state};

    if (!state->alive.load(std::memory_order_acquire) || state->controller == nullptr) {
      dispatch_async(dispatch_get_main_queue(), ^{
        replyHandler(nil, @"SV++ host shutting down");
      });
      return;
    }

    svpp::Result<std::string> res = std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "unknown svppRpc request"));
    if (kind == "rpc") {
      res = state->controller->DispatchRpc(method, args_json);
    } else if (kind == "endpoint") {
      if (endpoint == "/ui/state") {
        res = state->controller->GetUiStateJson();
      } else if (endpoint == "/ui/command") {
        res = state->controller->ApplyUiCommandJson(body_json);
      } else if (endpoint == "/api/wcp") {
        res = state->controller->DispatchWcpCommand(body_json);
      } else if (endpoint == "/ui/wave_diagram") {
        res = body_json.empty() ? svpp::Result<std::string>(state->controller->GetWaveDiagramJson())
                                : state->controller->ApplyWaveDiagramJson(body_json);
      } else if (endpoint.starts_with("/rpc/")) {
        const std::string_view rpc_name = std::string_view(endpoint).substr(5u);
        res = state->controller->DispatchRpc(rpc_name, body_json.empty() ? "{}" : body_json);
      } else {
        res = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "unknown endpoint: " + endpoint));
      }
    }

    if (res.has_value()) {
      std::string payload = std::move(*res);
      dispatch_async(dispatch_get_main_queue(), ^{
        NSString* nsPayload = LossyUtf8NSString(payload);
        if (nsPayload != nil) {
          replyHandler(nsPayload, nil);
        } else {
          replyHandler(nil, @"failed to encode SV++ host response as UTF-8");
        }
      });
    } else {
      std::string err_msg = res.error().message;
      dispatch_async(dispatch_get_main_queue(), ^{
        NSString* nsErr = LossyUtf8NSString(err_msg);
        replyHandler(nil, (nsErr != nil && [nsErr length] > 0) ? nsErr : @"SV++ host RPC error");
      });
    }
  });
}

- (void)webView:(WKWebView*)webView
    runOpenPanelWithParameters:(WKOpenPanelParameters*)parameters
              initiatedByFrame:(WKFrameInfo*)frame
             completionHandler:(void (^)(NSArray<NSURL*>* _Nullable URLs))completionHandler {
  (void)webView;
  (void)frame;
  if (g_host_shutting_down.load(std::memory_order_acquire)) {
    completionHandler(nil);
    return;
  }
  NSOpenPanel* panel = [NSOpenPanel openPanel];
  [panel setCanChooseFiles:YES];
  [panel setCanChooseDirectories:[parameters allowsDirectories]];
  [panel setAllowsMultipleSelection:[parameters allowsMultipleSelection]];
  [panel setAllowsOtherFileTypes:YES];
  if (self.mainWindow != nil) {
    [panel beginSheetModalForWindow:self.mainWindow
                  completionHandler:^(NSModalResponse result) {
                    if (result == NSModalResponseOK) {
                      NSArray<NSURL*>* urls = [panel URLs];
                      for (NSURL* u in urls) {
                        TrackSecurityScopedUrl(u, [parameters allowsDirectories]);
                      }
                      completionHandler(urls);
                    } else {
                      completionHandler(nil);
                    }
                  }];
  } else {
    if ([panel runModal] == NSModalResponseOK) {
      NSArray<NSURL*>* urls = [panel URLs];
      for (NSURL* u in urls) {
        TrackSecurityScopedUrl(u, [parameters allowsDirectories]);
      }
      completionHandler(urls);
    } else {
      completionHandler(nil);
    }
  }
}

- (void)detachWebView {
  self.webViewReady = NO;
  if (_bridgeState) {
    _bridgeState->StopEventPump();
  }
  if (self.webView != nil) {
    WKUserContentController* ucc = [[self.webView configuration] userContentController];
    [ucc removeScriptMessageHandlerForName:@"svppWindow"];
    if (_bridgeState != nullptr) {
      [ucc removeScriptMessageHandlerForName:@"svppRpc" contentWorld:[WKContentWorld pageWorld]];
    }
    [self.webView setNavigationDelegate:nil];
    [self.webView setUIDelegate:nil];
    self.webView = nil;
  }
}

- (void)windowWillClose:(NSNotification*)notification {
  if ([notification object] == self.mainWindow) {
    [self detachWebView];
    self.mainWindow = nil;
  }
}

- (void)application:(NSApplication*)application openURLs:(NSArray<NSURL*>*)urls {
  (void)application;
  for (NSURL* url in urls) {
    if (url == nil || ![url isFileURL]) {
      continue;
    }
    NSString* path = [url path];
    if (path == nil || [path length] == 0) {
      continue;
    }
    BOOL isDir = NO;
    [[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&isDir];
    if (!isDir && !IsSupportedDocumentExtension(path)) {
      continue;
    }
    TrackSecurityScopedUrl(url, isDir);
    [self dispatchOrQueuePath:path];
  }
}

- (BOOL)application:(NSApplication*)sender openFile:(NSString*)filename {
  if (filename == nil || [filename length] == 0) {
    return NO;
  }
  NSURL* url = [NSURL fileURLWithPath:filename];
  [self application:sender openURLs:@[ url ]];
  return YES;
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
  (void)webView;
  (void)navigation;
  self.webViewReady = YES;
  if (_bridgeState != nullptr && _bridgeState->controller != nullptr) {
    [self startInProcessEventPump];
    [self pushEventToWebView:@"ui_state"
                    dataJson:LossyUtf8NSString(_bridgeState->controller->GetUiStateJson())];
  }
  if (self.mainWindow != nil) {
    const BOOL isFullScreen = (([self.mainWindow styleMask] & NSWindowStyleMaskFullScreen) != 0);
    [self syncFullscreenStateToWebView:isFullScreen];
  }
  if ([self.pendingOpenPaths count] > 0) {
    NSArray<NSString*>* queued = [self.pendingOpenPaths copy];
    [self.pendingOpenPaths removeAllObjects];
    for (NSString* path in queued) {
      [self processOpenPath:path];
    }
  }
}

- (void)dispatchOrQueuePath:(NSString*)path {
  if (!self.webViewReady || self.webView == nil) {
    [self.pendingOpenPaths addObject:path];
    [self ensureMainWindowVisible];
    return;
  }
  [self ensureMainWindowVisible];
  [self processOpenPath:path];
}

- (void)processOpenPath:(NSString*)path {
  BOOL isDir = NO;
  [[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&isDir];
  const std::string cppPath = SafeStdString(path);
  if (isDir) {
    if (_callbacks.on_open_folder && _callbacks.on_open_folder(cppPath)) {
      [self notifyWebViewWorkspaceChanged:@"folder" path:path];
    }
  } else {
    if (_callbacks.on_open_file && _callbacks.on_open_file(cppPath)) {
      [self notifyWebViewWorkspaceChanged:@"file" path:path];
    }
  }
}

- (void)notifyWebViewWorkspaceChanged:(NSString*)kind path:(NSString*)path {
  if (self.webView == nil || !self.webViewReady) {
    return;
  }
  NSString* js = [NSString
      stringWithFormat:@"window.dispatchEvent(new CustomEvent('svpp:native-workspace-changed', "
                       @"{ detail: { kind: '%@', path: '%@' } }));",
                       EscapeJsSingleQuoted(kind), EscapeJsSingleQuoted(path)];
  [self.webView evaluateJavaScript:js completionHandler:nil];
}

- (void)handleMenuOpenFile:(id)sender {
  (void)sender;
  [self ensureMainWindowVisible];
  if (const auto chosen = svpp::studio::PickNativeDesktopFile(); chosen.has_value()) {
    [self dispatchOrQueuePath:[NSString stringWithUTF8String:chosen->c_str()]];
  }
}

- (void)handleMenuOpenFolder:(id)sender {
  (void)sender;
  [self ensureMainWindowVisible];
  if (const auto chosen = svpp::studio::PickNativeDesktopFolder(); chosen.has_value()) {
    [self dispatchOrQueuePath:[NSString stringWithUTF8String:chosen->c_str()]];
  }
}

- (void)handleMenuSaveLayout:(id)sender {
  (void)sender;
  [self ensureMainWindowVisible];
  if (self.webView != nil && self.webViewReady) {
    [self.webView
        evaluateJavaScript:@"window.dispatchEvent(new CustomEvent('svpp:native-save-layout'));"
         completionHandler:nil];
  }
}

- (void)handleMenuShowShortcuts:(id)sender {
  (void)sender;
  [self ensureMainWindowVisible];
  if (self.webView != nil && self.webViewReady) {
    [self.webView evaluateJavaScript:
                      @"window.dispatchEvent(new KeyboardEvent('keydown', { key: '?', bubbles: true }));"
                   completionHandler:nil];
  }
}

- (void)handleMenuShowCommandPalette:(id)sender {
  (void)sender;
  [self ensureMainWindowVisible];
  if (self.webView != nil && self.webViewReady) {
    [self.webView
        evaluateJavaScript:
            @"window.dispatchEvent(new KeyboardEvent('keydown', { key: 'k', metaKey: true, bubbles: true }));"
         completionHandler:nil];
  }
}

- (void)shutdownBridge {
  [self detachWebView];
  if (_bridgeState) {
    _bridgeState->Shutdown();
  }
}

- (void)applicationWillTerminate:(NSNotification*)notification {
  (void)notification;
  [self shutdownBridge];
  if (_callbacks.on_shutdown) {
    _callbacks.on_shutdown();
  }
  svpp::studio::ReleaseNativeSecurityScopedResources();
}

@end

namespace svpp::studio {

std::optional<std::string> PickNativeDesktopFile() {
  if (g_host_shutting_down.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  __block std::optional<std::string> chosen;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
      if (g_host_shutting_down.load(std::memory_order_acquire)) {
        return;
      }
      NSOpenPanel* panel = [NSOpenPanel openPanel];
      [panel setCanChooseFiles:YES];
      [panel setCanChooseDirectories:NO];
      [panel setAllowsMultipleSelection:NO];
      [panel setAllowsOtherFileTypes:YES];
      [panel setTitle:@"Open SystemVerilog, Filelist, Waveform, or Layout File"];
      NSArray<UTType*>* allowed = BuildAllowedContentTypes(
          {"sv", "svh", "v", "vh", "f", "flist", "vc", "vcd", "fst", "svppw"});
      if ([allowed count] > 0) {
        [panel setAllowedContentTypes:allowed];
      }
      if ([panel runModal] == NSModalResponseOK) {
        NSURL* url = [[panel URLs] firstObject];
        if (url != nil && [url path] != nil) {
          TrackSecurityScopedUrl(url, NO);
          chosen = SafeStdString([url path]);
        }
      }
    }
  };
  if ([NSThread isMainThread]) {
    runPanel();
  } else {
    dispatch_sync(dispatch_get_main_queue(), runPanel);
  }
  return chosen;
}

std::optional<std::string> PickNativeDesktopFolder() {
  if (g_host_shutting_down.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  __block std::optional<std::string> chosen;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
      if (g_host_shutting_down.load(std::memory_order_acquire)) {
        return;
      }
      NSOpenPanel* panel = [NSOpenPanel openPanel];
      [panel setCanChooseFiles:NO];
      [panel setCanChooseDirectories:YES];
      [panel setAllowsMultipleSelection:NO];
      [panel setTitle:@"Open SystemVerilog Project Folder"];
      [panel setPrompt:@"Open Folder"];
      if ([panel runModal] == NSModalResponseOK) {
        NSURL* url = [[panel URLs] firstObject];
        if (url != nil && [url path] != nil) {
          ReleaseFolderSecurityScopedUrls();
          TrackSecurityScopedUrl(url, YES);
          chosen = SafeStdString([url path]);
        }
      }
    }
  };
  if ([NSThread isMainThread]) {
    runPanel();
  } else {
    dispatch_sync(dispatch_get_main_queue(), runPanel);
  }
  return chosen;
}

std::optional<std::string> PickNativeDesktopSavePath(const NativeSaveDialogOptions& options) {
  if (g_host_shutting_down.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  __block std::optional<std::string> chosen;
  const std::string title = options.title.empty() ? "Save File" : options.title;
  const std::string default_name = options.default_name;
  const std::vector<std::string> exts = options.allowed_extensions;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
      if (g_host_shutting_down.load(std::memory_order_acquire)) {
        return;
      }
      NSSavePanel* panel = [NSSavePanel savePanel];
      NSString* nsTitle = LossyUtf8NSString(title);
      if (nsTitle != nil && [nsTitle length] > 0) {
        [panel setTitle:nsTitle];
      }
      if (!default_name.empty()) {
        NSString* nsName = LossyUtf8NSString(default_name);
        if (nsName != nil && [nsName length] > 0) {
          [panel setNameFieldStringValue:nsName];
        }
      }
      [panel setCanCreateDirectories:YES];
      [panel setAllowsOtherFileTypes:YES];
      NSArray<UTType*>* allowed = BuildAllowedContentTypes(exts);
      if ([allowed count] > 0) {
        [panel setAllowedContentTypes:allowed];
      }
      if ([panel runModal] == NSModalResponseOK) {
        NSURL* url = [panel URL];
        if (url != nil && [url path] != nil) {
          TrackSecurityScopedUrl(url, NO);
          chosen = SafeStdString([url path]);
        }
      }
    }
  };
  if ([NSThread isMainThread]) {
    runPanel();
  } else {
    dispatch_sync(dispatch_get_main_queue(), runPanel);
  }
  return chosen;
}

void ReleaseNativeSecurityScopedResources() {
  const std::scoped_lock lk(g_scope_mu);
  if (g_scoped_file_urls != nil) {
    for (NSURL* url in g_scoped_file_urls) {
      [url stopAccessingSecurityScopedResource];
    }
    [g_scoped_file_urls removeAllObjects];
  }
  if (g_scoped_folder_urls != nil) {
    for (NSURL* url in g_scoped_folder_urls) {
      [url stopAccessingSecurityScopedResource];
    }
    [g_scoped_folder_urls removeAllObjects];
  }
}

int RunNativeDesktopWindow(const std::string& url, const std::string& title,
                           NativeHostCallbacks callbacks) {
  g_host_shutting_down.store(false, std::memory_order_release);
  @autoreleasepool {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];

    SvppAppDelegate* delegate =
        [[SvppAppDelegate alloc] initWithUrl:[NSString stringWithUTF8String:url.c_str()]
                                       title:[NSString stringWithUTF8String:title.c_str()]
                                   callbacks:std::move(callbacks)];
    [app setDelegate:delegate];
    [app run];
    [delegate shutdownBridge];
    [app setDelegate:nil];
    ReleaseNativeSecurityScopedResources();
  }
  return 0;
}

}  // namespace svpp::studio
