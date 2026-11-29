#pragma once

#include "common/KestrelHttp.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace gclient::ui {

struct NoticeTextBlock {
    std::string text;
    bool        isHeading = false;
};

class ZYWebViewWin32 {
public:
    static ZYWebViewWin32* getInstance();

    static std::vector<NoticeTextBlock> parseHtmlToNoticeBlocks(std::string_view rawInput);

#ifdef _WIN32
    void setParentWindow(HWND hwnd);
#endif

    void displayWebView(int x, int y, int width, int height);
    void updateURL(const std::string& url);
    void openCustomWebView(int x,
                           int y,
                           int width,
                           int height,
                           const std::string& url,
                           bool showBg = false,
                           bool showCloseBtn = false,
                           const std::string& inlineHtml = {});
    void setHtmlContent(const std::string& html);
    void pollMainThread();
    void removeWebView();
    void onParentResized(int clientWidth, int clientHeight);
    void onParentDestroyed();
    void shutdown();

    bool isVisible() const { return m_visible.load(std::memory_order_acquire); }

    bool hasNativeHostWindow() const {
#ifdef _WIN32
        return m_hostHwnd != nullptr;
#else
        return false;
#endif
    }

    const std::string& currentUrl() const { return m_currentUrl; }
    const std::string& lastHtml() const { return m_lastHtml; }

private:
    struct PendingHtmlEvent {
        uint64_t    generation = 0;
        long        statusCode = 0;
        std::string url;
        std::string body;
        std::string error;
    };

    ZYWebViewWin32() = default;
    ~ZYWebViewWin32();

    void startAsyncUrlFetch(uint64_t generation, const std::string& url);
    void rebuildInSceneOverlay(const std::vector<NoticeTextBlock>& blocks);
    void detachInSceneOverlay();

#ifdef _WIN32
    HWND m_parentHwnd = nullptr;
    HWND m_hostHwnd   = nullptr;
#endif
    int         m_x            = 0;
    int         m_y            = 0;
    int         m_width        = 0;
    int         m_height       = 0;
    bool        m_showBg       = false;
    bool        m_showCloseBtn = false;
    std::atomic<bool>     m_visible{false};
    std::atomic<bool>     m_shuttingDown{false};
    std::atomic<uint64_t> m_requestGen{0};
    std::string m_currentUrl;
    std::string m_lastHtml;
    gclient::http::MainThreadEventQueue<PendingHtmlEvent> m_pendingEvents;
};

} // namespace gclient::ui
