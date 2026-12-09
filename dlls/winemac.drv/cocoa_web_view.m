/*
 * WINESKIN: a WebKit view of the Mac for the WebBrowser control (include/wine/wineskin_web_view.h)
 *
 * The view fills a view of a window's client surface (web_view.c), which follows the window. It
 * shows a page from a URL, or from its HTML. Links open in it. WebKit is loaded when the first view is
 * made, so that processes that show none don't load it.
 *
 * Copyright 2026 WFH Wineskin
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#import "config.h"
#import "macdrv.h"

#import <AppKit/AppKit.h>

#import "cocoa_app.h"
#import "cocoa_event.h"


WINE_DEFAULT_DEBUG_CHANNEL(macdrv);

/* The methods of WebKit's classes used here. WebKit's headers don't go with Wine's, and its classes are
 * looked up when it is loaded. */
@protocol WineWebView
- (id) initWithFrame:(NSRect)frame frameName:(NSString*)frameName groupName:(NSString*)groupName;
- (id) mainFrame;
- (void) setFrameLoadDelegate:(id)delegate;
- (void) stopLoading:(id)sender;
- (void) close;
@end

@protocol WineWebFrame
- (void) loadRequest:(NSURLRequest*)request;
- (void) loadData:(NSData*)data MIMEType:(NSString*)MIMEType textEncodingName:(NSString*)encodingName baseURL:(NSURL*)URL;
- (id) dataSource;
@end

@protocol WineWebDataSource
- (NSURLRequest*) request;
@end

typedef NSView<WineWebView> WebView;

/* Reports how loads end. */
@interface WineWebViewLoadDelegate : NSObject
@end

@implementation WineWebViewLoadDelegate

    - (void) webView:(WebView*)sender didFinishLoadForFrame:(id<WineWebFrame>)frame
    {
        if (frame != [sender mainFrame]) return;
        TRACE("loaded %s; view %s hidden %d in %s hidden %d, window %p\n",
              [[[[(id<WineWebDataSource>)[frame dataSource] request] URL] absoluteString] UTF8String],
              [NSStringFromRect([sender frame]) UTF8String], [sender isHiddenOrHasHiddenAncestor],
              [NSStringFromRect([[sender superview] frame]) UTF8String], [[sender superview] isHidden],
              [sender window]);
    }

    - (void) webView:(WebView*)sender didFailProvisionalLoadWithError:(NSError*)error forFrame:(id)frame
    {
        WARN("load failed: %s\n", [[error description] UTF8String]);
    }

    - (void) webView:(WebView*)sender didFailLoadWithError:(NSError*)error forFrame:(id)frame
    {
        WARN("load failed: %s\n", [[error description] UTF8String]);
    }

@end

static WineWebViewLoadDelegate *load_delegate;

/* On the main thread: WebKit takes the thread that loads it as its main thread. */
static Class web_view_class(void)
{
    static Class class;
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        if ([[NSBundle bundleWithPath:@"/System/Library/Frameworks/WebKit.framework"] load])
            class = NSClassFromString(@"WebView");
        load_delegate = [[WineWebViewLoadDelegate alloc] init];
    });
    return class;
}

/***********************************************************************
 *              macdrv_create_web_view
 *
 * A WebKit view that fills "parent" and is resized with it; NULL without WebKit.
 */
macdrv_webkit_view macdrv_create_web_view(WineContentView *parent)
{
@autoreleasepool
{
    __block WebView *view = nil;

    OnMainThread(^{
        NSView *superview = (NSView *)parent;
        Class class = web_view_class();

        if (!class) return;
        view = [[class alloc] initWithFrame:[superview bounds] frameName:nil groupName:nil];
        [view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
        [view setFrameLoadDelegate:load_delegate];
        [superview setAutoresizesSubviews:YES]; /* a view of its own (web_view.c), which Wine's don't do */
        [superview addSubview:view];
    });

    return (macdrv_webkit_view)view;
}
}

/***********************************************************************
 *              macdrv_web_view_load
 *
 * Shows the page at "url" (UTF-8; a Unix path for a file), or else the HTML "data" of "size" bytes.
 */
void macdrv_web_view_load(macdrv_webkit_view web_view, const char *url, const void *data, size_t size)
{
@autoreleasepool
{
    WebView *view = (WebView *)web_view;
    NSString *url_string = url ? [NSString stringWithUTF8String:url] : nil;
    NSURL *page_url = !url_string ? nil : url[0] == '/' ? [NSURL fileURLWithPath:url_string]
                                                        : [NSURL URLWithString:url_string];
    NSData *contents = page_url ? nil : [NSData dataWithBytes:data length:size];

    if (url && !page_url) return;
    /* The view may be disposed of before the block runs. */
    [view retain];
    [contents retain];
    [page_url retain];
    OnMainThreadAsync(^{
        if (page_url)
            [(id<WineWebFrame>)[view mainFrame] loadRequest:[NSURLRequest requestWithURL:page_url]];
        else
            [(id<WineWebFrame>)[view mainFrame] loadData:contents MIMEType:@"text/html" textEncodingName:nil
                                                 baseURL:nil];
        [contents release];
        [page_url release];
        [view release];
    });
}
}

/***********************************************************************
 *              macdrv_dispose_web_view
 */
void macdrv_dispose_web_view(macdrv_webkit_view web_view)
{
@autoreleasepool
{
    WebView *view = (WebView *)web_view;

    OnMainThread(^{
        [view stopLoading:nil];
        [view setFrameLoadDelegate:nil];
        [view close];
        [view removeFromSuperview];
        [view release];
    });
}
}
