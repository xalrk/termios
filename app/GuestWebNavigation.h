#ifndef GUEST_WEB_NAVIGATION_H
#define GUEST_WEB_NAVIGATION_H

#import <WebKit/WebKit.h>

// The answer for a navigation a content web view (termios web, termios
// preview, the JIT lane) lets go ahead. Plain WKNavigationActionPolicyAllow
// makes WebKit first try the URL as a universal link (tryInterceptNavigation
// in WebKit's NavigationState.mm) and, for a main-frame cross-host navigation
// it counts as user-initiated, hand it to the app that claims the domain:
// script the app runs counts as a user gesture, so a guest program could
// open other apps without the open.web consent. WebKit's
// _WKNavigationActionPolicyAllowWithoutTryingAppLink
// (WKNavigationDelegatePrivate.h, WKNavigationActionPolicyAllow + 2, since
// iOS 9 and the same in current WebKit) loads the page in the view instead,
// as Safari's own views do.
// It is SPI with no public equivalent; the value is defined here because the
// private header is not in the SDK. Every content web view answers with this.
static const WKNavigationActionPolicy GuestNavigationActionPolicyAllowHere =
        (WKNavigationActionPolicy) (WKNavigationActionPolicyAllow + 2);

#endif
