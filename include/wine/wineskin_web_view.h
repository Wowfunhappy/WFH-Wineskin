/*
 * WINESKIN: the native web view winemac.drv offers the WebBrowser control
 *
 * winemac.drv exports wineskin_web_view(), which shows a page in a WebKit view of the Mac that fills a
 * window and follows it as it moves, is resized and goes. ieframe shows the pages of the WebBrowser
 * control (Shell DocObject View) there when no HTML document object can be made for them: the wrappers
 * have no HTML engine of their own (mshtml is off in them). It finds the function with GetProcAddress()
 * on the loaded display driver. The view only shows the page: a program gets no document object for it.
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

#ifndef __WINE_WINESKIN_WEB_VIEW_H
#define __WINE_WINESKIN_WEB_VIEW_H

struct wineskin_web_view
{
    HWND hwnd;                  /* the window the view fills; the same window again shows another page there */
    const WCHAR *url;           /* the page: a URL WebKit loads (http, https, a file URL naming a Windows path); */
    const void *data;           /* or the page's HTML (url NULL), in the encoding it declares or WebKit finds; */
    UINT size;                  /* the size of data in bytes. Neither url nor data: the window shows no page. */
};

/* Called on the thread of the window. Returns S_OK when the view shows the page, and a failure when it can't. */
typedef HRESULT (CDECL *wineskin_web_view_func)(const struct wineskin_web_view *view);

/* how the page a window's view was last given has loaded: WINESKIN_WEB_VIEW_NONE when the window shows no page */
enum wineskin_web_view_load
{
    WINESKIN_WEB_VIEW_NONE,
    WINESKIN_WEB_VIEW_LOADING,
    WINESKIN_WEB_VIEW_LOADED,
    WINESKIN_WEB_VIEW_FAILED,
};

typedef UINT (CDECL *wineskin_web_view_state_func)(HWND hwnd);

#endif /* __WINE_WINESKIN_WEB_VIEW_H */
