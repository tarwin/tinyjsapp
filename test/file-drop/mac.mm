// What a real WKWebView does with a file/link dropped on a page (#133), with
// and without tinyjs's client script. No mouse: drags are fed straight to the
// view's NSDraggingDestination methods with a stand-in NSDraggingInfo, so
// WebKit's own default actions (open the file, insert its path) run for real.
// test/file-drop/run.sh builds and runs it.
#include <initializer_list>
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#include "../../native/tiny_client.h"

@interface FakeDrag : NSObject
@property(retain) NSPasteboard *pb;
@property NSPoint at;
@property(retain) NSWindow *win;
@property NSInteger seq;
@property BOOL animatesToDestination;
@property NSInteger numberOfValidItemsForDrop;
@property NSDraggingFormation draggingFormation;
@end
@implementation FakeDrag
- (NSPasteboard *)draggingPasteboard { return self.pb; }
- (NSPoint)draggingLocation { return self.at; }
- (NSPoint)draggedImageLocation { return self.at; }
- (NSImage *)draggedImage { return nil; }
- (NSWindow *)draggingDestinationWindow { return self.win; }
- (NSDragOperation)draggingSourceOperationMask { return NSDragOperationEvery; }
- (id)draggingSource { return nil; }
- (NSInteger)draggingSequenceNumber { return self.seq; }
- (void)slideDraggedImageTo:(NSPoint)p {}
- (NSSpringLoadingHighlight)springLoadingHighlight { return NSSpringLoadingHighlightNone; }
- (void)resetSpringLoading {}
- (void)enumerateDraggingItemsWithOptions:(NSDraggingItemEnumerationOptions)o
    forView:(NSView *)v classes:(NSArray *)c searchOptions:(NSDictionary *)s
    usingBlock:(void (^)(NSDraggingItem *, NSInteger, BOOL *))b {}
@end

// Notes every main-frame load the drop asks for, even one that then fails.
@interface NavSpy : NSObject <WKNavigationDelegate>
@property(retain) NSString *last;
@end
@implementation NavSpy
- (void)webView:(WKWebView *)wv decidePolicyForNavigationAction:(WKNavigationAction *)a
    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
  self.last = a.request.URL.absoluteString;
  decide(WKNavigationActionPolicyAllow);
}
@end

static void spin(double s) {
  [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:s]];
}

static NSString *PAGE =
    @"<title>app</title><style>*{margin:0}body>*{position:absolute;left:0;width:300px;"
     "height:40px;box-sizing:border-box}</style>"
     "<div id=blank style='top:0'>blank</div>"
     "<div id=edit contenteditable style='top:50px'></div>"
     "<textarea id=area style='top:100px'></textarea>"
     "<input id=file type=file style='top:150px'>"
     "<div id=zone style='top:200px'>zone</div>"
     "<script>window.log=[];zone.ondragover=e=>e.preventDefault();"
     "zone.ondrop=e=>{log.push('zone prevented='+e.defaultPrevented+' files='"
     "+e.dataTransfer.files.length);e.preventDefault()};</script>";

static NSString *STATE =
    @"JSON.stringify({edit:edit.textContent+(edit.querySelector('img,a')?'<el>':''),"
     "area:area.value,file:file.files.length,log})";

// Loads the page fresh, drops `write`'s pasteboard at y, returns what became of it.
static NSString *drop(bool client, CGFloat y, void (^write)(NSPasteboard *)) {
  static NSInteger seq = 100;
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 300, 300)
      styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
  w.releasedWhenClosed = NO;
  WKWebViewConfiguration *cfg = [WKWebViewConfiguration new];
  if (client)
    [cfg.userContentController addUserScript:[[WKUserScript alloc]
        initWithSource:[@"window.__invoke=async()=>null;"
            stringByAppendingString:[NSString stringWithUTF8String:TINY_CLIENT_JS]]
        injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES]];
  WKWebView *wv = [[WKWebView alloc] initWithFrame:w.contentView.bounds configuration:cfg];
  NavSpy *spy = [NavSpy new];
  wv.navigationDelegate = spy;
  [w.contentView addSubview:wv];
  [w orderBack:nil];
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"tinyjs-file-drop"];
  [[NSFileManager defaultManager] createDirectoryAtPath:dir
      withIntermediateDirectories:YES attributes:nil error:nil];
  NSString *page = [dir stringByAppendingPathComponent:@"app.html"];
  [PAGE writeToFile:page atomically:YES encoding:NSUTF8StringEncoding error:nil];
  [wv loadFileURL:[NSURL fileURLWithPath:page]
      allowingReadAccessToURL:[NSURL fileURLWithPath:@"/"]];
  for (int i = 0; i < 100 && (wv.loading || ![wv.title isEqual:@"app"]); i++) spin(0.05);
  spin(0.3);

  FakeDrag *d = [FakeDrag new];
  d.pb = [NSPasteboard pasteboardWithUniqueName];
  [d.pb clearContents];
  write(d.pb);
  d.at = NSMakePoint(200, 300 - y);
  d.win = w;
  d.seq = ++seq;
  id<NSDraggingInfo> info = (id<NSDraggingInfo>)d;
  [wv draggingEntered:info];
  spin(0.2);
  // WKWebView answers with the previous update's verdict, so ask repeatedly
  for (int i = 0; i < 4; i++) { [wv draggingUpdated:info]; spin(0.1); }
  if ([wv prepareForDragOperation:info]) [wv performDragOperation:info];
  spin(1.0);

  NSString *url = spy.last;
  __block NSString *out = nil;
  if (![url hasSuffix:@"/app.html"])
    out = [@"NAVIGATED to " stringByAppendingString:url ? url.lastPathComponent : @"nil"];
  else
    [wv evaluateJavaScript:STATE completionHandler:^(id r, NSError *e) {
      out = r ? r : [@"error " stringByAppendingString:e.description];
    }];
  for (int i = 0; i < 60 && !out; i++) spin(0.05);
  [w close];
  return out ? out : @"no answer";
}

int main() {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSString *pic = [NSTemporaryDirectory() stringByAppendingPathComponent:@"tinyjs-drop-pic.png"];
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
        pixelsWide:8 pixelsHigh:8 bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}]
        writeToFile:pic atomically:YES];
    typedef void (^Fill)(NSPasteboard *);
    Fill file = ^(NSPasteboard *pb) { [pb writeObjects:@[ [NSURL fileURLWithPath:pic] ]]; };
    Fill link = ^(NSPasteboard *pb) {
      [pb writeObjects:@[ [NSURL URLWithString:@"http://127.0.0.1:9/dropped"] ]];
    };
    Fill text = ^(NSPasteboard *pb) { [pb writeObjects:@[ @"hello" ]]; };
    NSString *nothing = @"{\"edit\":\"\",\"area\":\"\",\"file\":0,\"log\":[]}";
    struct Case { const char *name; CGFloat y; Fill fill; NSString *want; };
    std::initializer_list<Case> cases = {
      {"file on blank page", 20, file, nothing},
      {"file on contenteditable", 70, file, nothing},
      {"file on textarea", 120, file, nothing},
      {"file on <input type=file>", 170, file, @"\"file\":1"},
      {"file on the page's drop zone", 220, file, @"zone prevented=false files=1"},
      {"link on blank page", 20, link, nothing},
      {"link on textarea", 120, link, @"\"area\":\"http://127.0.0.1:9/dropped\""},
      {"text on textarea", 120, text, @"\"area\":\"hello\""},
      {"text on contenteditable", 70, text, @"\"edit\":\"hello\""},
    };
    int bad = 0;
    for (const Case &c : cases) {
      NSString *bare = drop(false, c.y, c.fill), *ours = drop(true, c.y, c.fill);
      bool ok = [ours containsString:c.want];
      bad += !ok;
      printf("%s %s\n     bare webview: %s\n     with tiny.js: %s\n", ok ? "ok  " : "FAIL",
             c.name, bare.UTF8String, ours.UTF8String);
      fflush(stdout);
    }
    printf("%s\n", bad ? "FAILED" : "all passed");
    return bad ? 1 : 0;
  }
}
