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
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "native_host.hpp"

namespace {

std::mutex g_scope_mu;
NSMutableArray<NSURL*>* g_scoped_file_urls = nil;
NSMutableArray<NSURL*>* g_scoped_folder_urls = nil;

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

}  // namespace

@interface SvppAppDelegate
    : NSObject <NSApplicationDelegate, NSWindowDelegate, WKNavigationDelegate,
                WKScriptMessageHandler>
@property(nonatomic, strong) NSWindow* mainWindow;
@property(nonatomic, strong) WKWebView* webView;
@property(nonatomic, copy) NSString* initialUrl;
@property(nonatomic, copy) NSString* windowTitle;
@property(nonatomic, assign) BOOL webViewReady;
@property(nonatomic, strong) NSMutableArray<NSString*>* pendingOpenPaths;
@property(nonatomic, assign) svpp::studio::NativeHostCallbacks callbacks;

- (instancetype)initWithUrl:(NSString*)url
                      title:(NSString*)title
                  callbacks:(svpp::studio::NativeHostCallbacks)cbs;
- (void)ensureMainWindowVisible;
- (void)installMainMenu;
- (void)dispatchOrQueuePath:(NSString*)path;
- (void)processOpenPath:(NSString*)path;
- (void)notifyWebViewWorkspaceChanged:(NSString*)kind path:(NSString*)path;
- (void)handleMenuOpenFile:(id)sender;
- (void)handleMenuOpenFolder:(id)sender;
- (void)handleMenuSaveLayout:(id)sender;
@end

@implementation SvppAppDelegate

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

  [app setMainMenu:menubar];
  [app setWindowsMenu:windowMenu];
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
    NSString* initJs =
        @"window.__SVPP_NATIVE_MACOS__ = true;"
         "document.documentElement.dataset.platform = 'macos';"
         "document.documentElement.dataset.fullscreen = 'false';";
    WKUserScript* initScript =
        [[WKUserScript alloc] initWithSource:initJs
                               injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                            forMainFrameOnly:YES];
    [ucc addUserScript:initScript];
    [ucc addScriptMessageHandler:self name:@"svppWindow"];
    [config setUserContentController:ucc];
    WKWebView* webview = [[WKWebView alloc] initWithFrame:frame configuration:config];
    [webview setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
    [webview setNavigationDelegate:self];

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

- (void)windowWillClose:(NSNotification*)notification {
  if ([notification object] == self.mainWindow) {
    self.webViewReady = NO;
    [[[self.webView configuration] userContentController]
        removeScriptMessageHandlerForName:@"svppWindow"];
    [self.webView setNavigationDelegate:nil];
    self.webView = nil;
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
  const std::string cppPath([path UTF8String]);
  if (isDir) {
    if (self.callbacks.on_open_folder && self.callbacks.on_open_folder(cppPath)) {
      [self notifyWebViewWorkspaceChanged:@"folder" path:path];
    }
  } else {
    if (self.callbacks.on_open_file && self.callbacks.on_open_file(cppPath)) {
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

- (void)applicationWillTerminate:(NSNotification*)notification {
  (void)notification;
  if (self.callbacks.on_shutdown) {
    self.callbacks.on_shutdown();
  }
  svpp::studio::ReleaseNativeSecurityScopedResources();
}

@end

namespace svpp::studio {

std::optional<std::string> PickNativeDesktopFile() {
  __block std::optional<std::string> chosen;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
      NSOpenPanel* panel = [NSOpenPanel openPanel];
      [panel setCanChooseFiles:YES];
      [panel setCanChooseDirectories:NO];
      [panel setAllowsMultipleSelection:NO];
      [panel setAllowsOtherFileTypes:YES];
      [panel setTitle:@"Open SystemVerilog, Waveform, or Layout File"];
      NSArray<UTType*>* allowed =
          BuildAllowedContentTypes({"sv", "svh", "v", "vh", "vcd", "fst", "svppw"});
      if ([allowed count] > 0) {
        [panel setAllowedContentTypes:allowed];
      }
      if ([panel runModal] == NSModalResponseOK) {
        NSURL* url = [[panel URLs] firstObject];
        if (url != nil && [url path] != nil) {
          TrackSecurityScopedUrl(url, NO);
          chosen = std::string([[url path] UTF8String]);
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
  __block std::optional<std::string> chosen;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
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
          chosen = std::string([[url path] UTF8String]);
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
  __block std::optional<std::string> chosen;
  const std::string title = options.title.empty() ? "Save File" : options.title;
  const std::string default_name = options.default_name;
  const std::vector<std::string> exts = options.allowed_extensions;
  void (^runPanel)(void) = ^{
    @autoreleasepool {
      NSSavePanel* panel = [NSSavePanel savePanel];
      [panel setTitle:[NSString stringWithUTF8String:title.c_str()]];
      if (!default_name.empty()) {
        [panel setNameFieldStringValue:[NSString stringWithUTF8String:default_name.c_str()]];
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
          chosen = std::string([[url path] UTF8String]);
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
  @autoreleasepool {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];

    SvppAppDelegate* delegate =
        [[SvppAppDelegate alloc] initWithUrl:[NSString stringWithUTF8String:url.c_str()]
                                       title:[NSString stringWithUTF8String:title.c_str()]
                                   callbacks:std::move(callbacks)];
    [app setDelegate:delegate];
    [app run];
    [app setDelegate:nil];
    ReleaseNativeSecurityScopedResources();
  }
  return 0;
}

}  // namespace svpp::studio
