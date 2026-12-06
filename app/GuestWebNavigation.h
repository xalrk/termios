#ifndef GUEST_WEB_NAVIGATION_H
#define GUEST_WEB_NAVIGATION_H

#import <WebKit/WebKit.h>
#import "GuestPolicy.h"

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

// A page's request for the camera, the microphone or motion and orientation
// (WKUIDelegate). Never granted silently: in a view shown to the owner,
// WebKit's own prompt, which names the page's origin, may ask only when the
// capability that covers the request (camera, record, sensor) is allowed now
// without a prompt of Termios's own; otherwise, and always in a headless
// view, the request is denied. Refusals of a shown page are logged.
static inline WKPermissionDecision guest_web_device_decision(BOOL shown, bool camera, bool microphone, bool motion,
        WKSecurityOrigin *origin) {
    if (!shown)
        return WKPermissionDecisionDeny;
    return guest_policy_web_page_device_allowed(camera, microphone, motion, origin.host.UTF8String) ?
            WKPermissionDecisionPrompt : WKPermissionDecisionDeny;
}

static inline WKPermissionDecision guest_web_capture_decision(BOOL shown, WKMediaCaptureType type,
        WKSecurityOrigin *origin) {
    return guest_web_device_decision(shown, type != WKMediaCaptureTypeMicrophone, type != WKMediaCaptureTypeCamera,
            false, origin);
}

// WKUIDelegate has no public decision for navigator.geolocation: WebKit asks
// with its own prompt when the app holds a location authorization (as it
// does once keep-alive has used location), and otherwise iOS asks for one,
// naming Termios. Unless the location capability is allowed now, pages get
// this script at document start in every frame, which takes the API away
// from the page's own world. Best effort: a frame WebKit runs no user script
// in (an empty frame made by script, for example) can still reach it there.
static inline void guest_web_limit_geolocation(WKUserContentController *content) {
    if (guest_policy_allowed_now(GUEST_CAP_LOCATION, ""))
        return;
    static NSString *const source = @"(() => {"
        "try { delete Navigator.prototype.geolocation; } catch (e) {}"
        "try { Object.defineProperty(Navigator.prototype, 'geolocation', "
        "{get() { return undefined; }, configurable: false}); } catch (e) {}"
        "})();";
    [content addUserScript:[[WKUserScript alloc] initWithSource:source
            injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO
            inContentWorld:WKContentWorld.pageWorld]];
}

#endif
