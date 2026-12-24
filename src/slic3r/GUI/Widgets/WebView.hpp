#ifndef slic3r_GUI_WebView_hpp_
#define slic3r_GUI_WebView_hpp_

#include <optional>

#include <wx/webview.h>

#include "WebViewWatcher.hpp"

class WebView
{
public:
    // Creation.
    static wxWebView *CreateWebView(
        wxWindow *parent, wxString const &url, wxString const &name = wxEmptyString,
        Slic3r::GUI::WebViewProtectionMode mode = Slic3r::GUI::WebViewProtectionMode::DiagnosticsOnly);
    static std::optional<Slic3r::GUI::WebViewWatcher::Fault> CreationFault(wxWebView *webView);
    static bool ValidateLocalTarget(wxWebView *webView, const wxString &url);

    // Page operations.
    static void LoadUrl(wxWebView * webView, wxString const &url);
    static bool RunScript(wxWebView *webView, wxString const &msg, bool force_execute = false);

    // Ready watchdog.
    static void StartReadyWatchdog(wxWebView *webView);
    static void CancelReadyWatchdog(wxWebView *webView);
    static bool NotifyReady(wxWebView *webView);
    static void SetReadyWatchdogPaused(wxWebView *webView, bool paused);

    //y83
    static void SetTokenCookie(wxWebView * webView, wxString const & name, wxString const & value,
                               wxString const & domain, wxString const & path,
                               bool secure, bool httpOnly, double expires);

    // Recovery.
    static void CancelRecovery(wxWebView *webView);

    static void RecreateAll();

    // Re-apply the "enable_webview_devtools" preference to every live webview,
    // so toggling it in Preferences takes effect without restarting Studio.
    static void ApplyDevToolsSetting();

    // Cookies.
    // Remove WebView cookies named "token" on domains containing "qidi3d".
    // Windows: WebView2 CookieManager; macOS: WKHTTPCookieStore (default data store).
    static void ClearQIDI3DTokenCookies();

    // Backend setup.
    static wxString BuildEdgeUserDataPath();
};

#endif // !slic3r_GUI_WebView_hpp_
