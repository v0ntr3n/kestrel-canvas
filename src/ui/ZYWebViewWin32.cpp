#include "ui/ZYWebViewWin32.h"
#include "common/KestrelBinaryReader.h"
#include "common/KestrelJson.h"
#include "common/KestrelUtf8.h"
#include "diagnostics/CrashAndTelemetry.h"

#if defined(GCLIENT_USE_COCOS2DX) && !defined(GCLIENT_STANDALONE_BUILD)
#include "compat/Axmol226Compat.h"
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <thread>

#ifdef _WIN32
#include <shellapi.h>
#ifdef GCLIENT_ENABLE_WEBVIEW2
#include <wrl.h>
#include "WebView2.h"
#endif
#endif

namespace gclient::ui {

namespace {

constexpr const char* kOverlayNodeName = "__kestrel_custom_webview__";
constexpr int         kOverlayLocalZOrder = 9999;

void appendCodepointUtf8(uint32_t cp, std::string& out) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return;
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string decodeHtmlEntities(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] != '&') {
            out.push_back(input[i]);
            ++i;
            continue;
        }
        const size_t semi = input.find(';', i + 1);
        if (semi == std::string_view::npos || (semi - i) > 14) {
            out.push_back(input[i]);
            ++i;
            continue;
        }
        const std::string_view ent = input.substr(i + 1, semi - i - 1);
        if (!ent.empty() && ent[0] == '#') {
            uint32_t cp = 0;
            bool ok = false;
            if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                char* endp = nullptr;
                const std::string hexStr(ent.substr(2));
                const unsigned long v = std::strtoul(hexStr.c_str(), &endp, 16);
                if (endp && endp != hexStr.c_str() && *endp == '\0') {
                    cp = static_cast<uint32_t>(v);
                    ok = true;
                }
            } else if (ent.size() > 1) {
                char* endp = nullptr;
                const std::string decStr(ent.substr(1));
                const unsigned long v = std::strtoul(decStr.c_str(), &endp, 10);
                if (endp && endp != decStr.c_str() && *endp == '\0') {
                    cp = static_cast<uint32_t>(v);
                    ok = true;
                }
            }
            if (ok) {
                if (cp == 0xA0u) out.push_back(' ');
                else appendCodepointUtf8(cp, out);
                i = semi + 1;
                continue;
            }
        } else {
            const std::string low = gclient::common::toLowerAscii(ent);
            if (low == "nbsp")      { out.push_back(' ');         i = semi + 1; continue; }
            if (low == "amp")       { out.push_back('&');         i = semi + 1; continue; }
            if (low == "lt")        { out.push_back('<');         i = semi + 1; continue; }
            if (low == "gt")        { out.push_back('>');         i = semi + 1; continue; }
            if (low == "quot")      { out.push_back('"');         i = semi + 1; continue; }
            if (low == "apos")      { out.push_back('\'');       i = semi + 1; continue; }
            if (low == "ndash")     { out.append("\xE2\x80\x93"); i = semi + 1; continue; }
            if (low == "mdash")     { out.append("\xE2\x80\x94"); i = semi + 1; continue; }
            if (low == "bull")      { out.append("\xE2\x80\xA2"); i = semi + 1; continue; }
            if (low == "copy")      { out.append("\xC2\xA9");     i = semi + 1; continue; }
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string normalizeInlineWhitespace(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    bool prevSpace = true;
    for (unsigned char c : raw) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

size_t findAsciiCI(std::string_view haystack, std::string_view needle, size_t startPos) {
    if (needle.empty() || startPos + needle.size() > haystack.size()) return std::string_view::npos;
    for (size_t i = startPos; i + needle.size() <= haystack.size(); ++i) {
        if (gclient::common::equalsAsciiCI(haystack.substr(i, needle.size()), needle)) {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string stripTagSectionCI(std::string_view src, std::string_view openPrefix, std::string_view closeTag) {
    std::string out;
    out.reserve(src.size());
    size_t pos = 0;
    while (pos < src.size()) {
        const size_t openIdx = findAsciiCI(src, openPrefix, pos);
        if (openIdx == std::string_view::npos) {
            out.append(src.substr(pos));
            break;
        }
        out.append(src.substr(pos, openIdx - pos));
        const size_t closeIdx = findAsciiCI(src, closeTag, openIdx + openPrefix.size());
        if (closeIdx == std::string_view::npos) {
            break;
        }
        pos = closeIdx + closeTag.size();
    }
    return out;
}

std::string stripHtmlComments(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    size_t pos = 0;
    while (pos < src.size()) {
        const size_t cStart = src.find("<!--", pos);
        if (cStart == std::string_view::npos) {
            out.append(src.substr(pos));
            break;
        }
        out.append(src.substr(pos, cStart - pos));
        const size_t cEnd = src.find("-->", cStart + 4);
        if (cEnd == std::string_view::npos) break;
        pos = cEnd + 3;
    }
    return out;
}

} // namespace

ZYWebViewWin32* ZYWebViewWin32::getInstance() {
    static ZYWebViewWin32 instance;
    return &instance;
}

ZYWebViewWin32::~ZYWebViewWin32() {
    shutdown();
}

std::vector<NoticeTextBlock> ZYWebViewWin32::parseHtmlToNoticeBlocks(std::string_view rawInput) {
    std::string working(gclient::common::trimAscii(rawInput));
    if (working.empty()) return {};

    // Unwrap MAPI JSON envelope (e.g. {"errornu":"0","data":"<h3>...</h3>"}) if present
    if (working.front() == '{') {
        gclient::json::JsonValue parsed;
        if (gclient::json::parse(working, parsed) && parsed.isObject()) {
            for (const char* key : {"data", "html", "notice", "content"}) {
                if (const auto* val = parsed.find(key); val && val->isString() && !val->strVal.empty()) {
                    working = val->strVal;
                    break;
                }
            }
        }
    }

    working = stripHtmlComments(working);
    working = stripTagSectionCI(working, "<head", "</head>");
    working = stripTagSectionCI(working, "<script", "</script>");
    working = stripTagSectionCI(working, "<style", "</style>");

    std::vector<NoticeTextBlock> blocks;
    std::string curRaw;
    std::string pendingPrefix;
    bool inHeading = false;

    auto flushBlock = [&](bool forceHeading) {
        std::string decoded = normalizeInlineWhitespace(decodeHtmlEntities(curRaw));
        curRaw.clear();
        if (!decoded.empty()) {
            if (!pendingPrefix.empty()) {
                decoded = pendingPrefix + decoded;
                pendingPrefix.clear();
            }
            blocks.push_back(NoticeTextBlock{std::move(decoded), forceHeading || inHeading});
        } else {
            pendingPrefix.clear();
        }
    };

    size_t i = 0;
    while (i < working.size()) {
        if (working[i] != '<') {
            curRaw.push_back(working[i]);
            ++i;
            continue;
        }
        const size_t gt = working.find('>', i + 1);
        if (gt == std::string_view::npos) {
            curRaw.append(working.substr(i));
            break;
        }
        std::string_view tagContent = gclient::common::trimAscii(
            std::string_view(working).substr(i + 1, gt - i - 1));
        i = gt + 1;
        if (tagContent.empty() || tagContent.front() == '!' || tagContent.front() == '?') {
            continue;
        }

        bool isClosing = false;
        if (tagContent.front() == '/') {
            isClosing = true;
            tagContent = gclient::common::trimAscii(tagContent.substr(1));
        }
        if (!tagContent.empty() && tagContent.back() == '/') {
            tagContent = gclient::common::trimAscii(tagContent.substr(0, tagContent.size() - 1));
        }

        size_t nameEnd = 0;
        while (nameEnd < tagContent.size() &&
               !std::isspace(static_cast<unsigned char>(tagContent[nameEnd])) &&
               tagContent[nameEnd] != '/') {
            ++nameEnd;
        }
        const std::string tagName = gclient::common::toLowerAscii(tagContent.substr(0, nameEnd));

        const bool isHeadingTag =
            (tagName.size() == 2 && tagName[0] == 'h' && tagName[1] >= '1' && tagName[1] <= '6') ||
            tagName == "title";

        if (isHeadingTag) {
            if (isClosing) {
                flushBlock(true);
                inHeading = false;
            } else {
                flushBlock(false);
                inHeading = true;
            }
        } else if (tagName == "li") {
            flushBlock(false);
            if (!isClosing) {
                pendingPrefix = "\xE2\x80\xA2 ";
            }
        } else if (tagName == "br" || tagName == "p" || tagName == "div" ||
                   tagName == "tr" || tagName == "hr" || tagName == "section" ||
                   tagName == "article" || tagName == "header" || tagName == "footer" ||
                   tagName == "ul" || tagName == "ol" || tagName == "blockquote") {
            flushBlock(false);
        } else if (tagName == "td" || tagName == "th") {
            if (isClosing) curRaw.append("  ");
        }
    }
    flushBlock(false);
    return blocks;
}

#ifdef _WIN32
void ZYWebViewWin32::setParentWindow(HWND hwnd) {
    m_parentHwnd = (hwnd && ::IsWindow(hwnd)) ? hwnd : nullptr;
}
#endif

void ZYWebViewWin32::displayWebView(int x, int y, int width, int height) {
    m_x = x;
    m_y = y;
    m_width = std::max(0, width);
    m_height = std::max(0, height);
    m_showBg = false;
    m_showCloseBtn = false;

#if defined(_WIN32) && defined(GCLIENT_ENABLE_WEBVIEW2)
    if (m_width <= 0 || m_height <= 0) {
        m_visible.store(false, std::memory_order_release);
        return;
    }
    m_visible.store(true, std::memory_order_release);
    if (!m_parentHwnd || !::IsWindow(m_parentHwnd)) {
        diagnostics::CrashAndTelemetry::log(
            diagnostics::LogLevel::Warn, "ZYWebViewWin32",
            "displayWebView called before valid parent HWND was bound.");
        return;
    }
    if (!m_hostHwnd || !::IsWindow(m_hostHwnd)) {
        m_hostHwnd = ::CreateWindowExW(
            0, L"STATIC", L"",
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            m_x, m_y, m_width, m_height,
            m_parentHwnd, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    } else {
        ::MoveWindow(m_hostHwnd, m_x, m_y, m_width, m_height, TRUE);
        ::ShowWindow(m_hostHwnd, SW_SHOW);
    }
#else
    m_visible.store(m_width > 0 && m_height > 0, std::memory_order_release);
    diagnostics::CrashAndTelemetry::log(
        diagnostics::LogLevel::Info, "ZYWebViewWin32",
        "displayWebView(%d,%d,%d,%d): using in-scene Axmol notice renderer.",
        m_x, m_y, m_width, m_height);
#endif
}

void ZYWebViewWin32::openCustomWebView(int x,
                                       int y,
                                       int width,
                                       int height,
                                       const std::string& url,
                                       bool showBg,
                                       bool showCloseBtn,
                                       const std::string& inlineHtml) {
    m_shuttingDown.store(false, std::memory_order_release);
    m_x = x;
    m_y = y;
    m_width = std::max(0, width);
    m_height = std::max(0, height);
    m_showBg = showBg;
    m_showCloseBtn = showCloseBtn;
    m_currentUrl = url;
    m_visible.store(true, std::memory_order_release);

    const uint64_t gen = m_requestGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_pendingEvents.clear();

    diagnostics::CrashAndTelemetry::log(
        diagnostics::LogLevel::Info, "ZYWebViewWin32",
        "openCustomWebView(%d,%d,%dx%d, showBg=%d, showClose=%d, inlineHtml=%zuB): %s",
        m_x, m_y, m_width, m_height, m_showBg ? 1 : 0, m_showCloseBtn ? 1 : 0,
        inlineHtml.size(), url.c_str());

    if (!inlineHtml.empty()) {
        setHtmlContent(inlineHtml);
    } else {
        rebuildInSceneOverlay({NoticeTextBlock{"Äang táº£i thÃ´ng bÃ¡o...", false}});
    }

    if (!url.empty() &&
        (gclient::common::startsWithAsciiCI(url, "http://") ||
         gclient::common::startsWithAsciiCI(url, "https://"))) {
        startAsyncUrlFetch(gen, url);
    }
}

void ZYWebViewWin32::setHtmlContent(const std::string& html) {
    m_lastHtml = html;
    if (!m_visible.load(std::memory_order_acquire)) return;
    auto blocks = parseHtmlToNoticeBlocks(html);
    if (blocks.empty() && !gclient::common::trimAscii(html).empty()) {
        blocks.push_back(NoticeTextBlock{std::string(gclient::common::trimAscii(html)), false});
    }
    rebuildInSceneOverlay(blocks);
}

void ZYWebViewWin32::updateURL(const std::string& url) {
    m_currentUrl = url;
    if (url.empty()) return;

#if defined(_WIN32) && defined(GCLIENT_ENABLE_WEBVIEW2)
    diagnostics::CrashAndTelemetry::log(
        diagnostics::LogLevel::Info, "ZYWebViewWin32",
        "WebView2 navigating to: %s", url.c_str());
#else
    if (gclient::utf8::readEnvBool({"GCLIENT_WEBVIEW_EXTERNAL_FALLBACK"}, false)) {
#ifdef _WIN32
        if (gclient::common::startsWithAsciiCI(url, "http://") ||
            gclient::common::startsWithAsciiCI(url, "https://")) {
            const std::wstring wideUrl = gclient::utf8::utf8ToWide(url);
            if (!wideUrl.empty()) {
                HWND owner = (m_parentHwnd && ::IsWindow(m_parentHwnd)) ? m_parentHwnd : nullptr;
                ::ShellExecuteW(owner, L"open", wideUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
#endif
        return;
    }

    m_visible.store(true, std::memory_order_release);
    const uint64_t gen = m_requestGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (m_lastHtml.empty()) {
        rebuildInSceneOverlay({NoticeTextBlock{"Äang táº£i thÃ´ng bÃ¡o...", false}});
    }
    startAsyncUrlFetch(gen, url);
#endif
}

void ZYWebViewWin32::startAsyncUrlFetch(uint64_t generation, const std::string& url) {
#if GCLIENT_HTTP_HAS_CURL
    const std::string overrideBase = gclient::utf8::firstNonEmptyEnv(
        {"KESTREL_MAPI_URL", "COBALT_MAPI_URL", "GCLIENT_MAPI_URL"});
    const std::string resolvedUrl = gclient::http::EndpointRewritePolicy::rewriteToBase(url, overrideBase);
    const bool verifyPeer = !gclient::utf8::readEnvBool({"GCLIENT_INSECURE_TLS"}, false);
    const std::string caBundle = gclient::utf8::firstNonEmptyEnv({"GCLIENT_CA_BUNDLE", "CURL_CA_BUNDLE"});

    std::thread([this, generation, resolvedUrl, verifyPeer, caBundle]() {
        if (m_shuttingDown.load(std::memory_order_acquire) ||
            m_requestGen.load(std::memory_order_acquire) != generation) {
            return;
        }
        auto resp = gclient::http::performCurlRequest(
            resolvedUrl, nullptr, {}, 4000, 8000, verifyPeer, caBundle);
        if (m_shuttingDown.load(std::memory_order_acquire) ||
            m_requestGen.load(std::memory_order_acquire) != generation) {
            return;
        }
        m_pendingEvents.push(PendingHtmlEvent{
            generation,
            resp.statusCode,
            resolvedUrl,
            std::move(resp.body),
            std::move(resp.error),
        });
    }).detach();
#else
    (void)generation;
    (void)url;
#endif
}

void ZYWebViewWin32::pollMainThread() {
    if (m_shuttingDown.load(std::memory_order_acquire)) {
        m_pendingEvents.clear();
        return;
    }
    m_pendingEvents.drainForEach([this](PendingHtmlEvent&& ev) {
        if (!m_visible.load(std::memory_order_acquire)) return;
        if (ev.generation != m_requestGen.load(std::memory_order_acquire)) return;
        if (ev.error.empty() && ev.statusCode >= 200 && ev.statusCode < 300 && !ev.body.empty()) {
            setHtmlContent(ev.body);
            diagnostics::CrashAndTelemetry::log(
                diagnostics::LogLevel::Info, "ZYWebViewWin32",
                "Rendered notice HTML (%zu bytes, HTTP %ld) from %s",
                m_lastHtml.size(), ev.statusCode, ev.url.c_str());
        } else {
            diagnostics::CrashAndTelemetry::log(
                diagnostics::LogLevel::Warn, "ZYWebViewWin32",
                "Notice fetch failed (HTTP %ld, err='%s') for %s",
                ev.statusCode, ev.error.c_str(), ev.url.c_str());
        }
    });
}

void ZYWebViewWin32::rebuildInSceneOverlay(const std::vector<NoticeTextBlock>& blocks) {
#if defined(GCLIENT_USE_COCOS2DX) && !defined(GCLIENT_STANDALONE_BUILD)
    ax::Director* director = ax::Director::getInstance();
    if (!director) return;
    ax::Scene* scene = director->getRunningScene();
    if (!scene) return;

    detachInSceneOverlay();
    if (!m_visible.load(std::memory_order_acquire)) return;

    const ax::Vec2 designSz = director->getWinSize();
    if (designSz.width < 1.0f || designSz.height < 1.0f) return;

    ax::Vec2 frameSz = designSz;
    if (auto* rv = director->getRenderView()) {
        const ax::Vec2 fs = rv->getFrameSize();
        if (fs.width >= 1.0f && fs.height >= 1.0f) frameSz = fs;
    }

    const float sx = designSz.width / frameSz.width;
    const float sy = designSz.height / frameSz.height;

    float boxW = (m_width > 0) ? (static_cast<float>(m_width) * sx) : (designSz.width * 0.74f);
    float boxH = (m_height > 0) ? (static_cast<float>(m_height) * sy) : (designSz.height * 0.70f);
    float boxX = static_cast<float>(m_x) * sx;
    float boxY = designSz.height - (static_cast<float>(m_y) * sy) - boxH;

    // Keep embedded parchment notice content cleanly inside the inner scroll area
    // (below the ornate top title ribbon and above the bottom confirm button).
    if (!m_showBg) {
        const float maxParchmentTop = designSz.height - 96.0f;
        const float curTop = boxY + boxH;
        if (curTop > maxParchmentTop && maxParchmentTop > boxY + 80.0f) {
            boxH = maxParchmentTop - boxY;
        }
        if (boxW > 96.0f) {
            boxX += 20.0f;
            boxW -= 40.0f;
        }
    }

    boxW = std::max(80.0f, boxW);
    boxH = std::max(60.0f, boxH);

    auto* container = ax::ui::Layout::create();
    if (!container) return;
    container->setName(kOverlayNodeName);
    container->ignoreContentAdaptWithSize(false);
    container->setAnchorPoint(ax::Vec2::ZERO);
    container->setPosition(ax::Vec2(boxX, boxY));
    container->setContentSize(ax::Vec2(boxW, boxH));
    container->setClippingType(ax::ui::Layout::ClippingType::SCISSOR);
    container->setClippingEnabled(true);
    container->setOnExitCallback([this]() {
        m_visible.store(false, std::memory_order_release);
    });
    if (m_showBg) {
        container->setBackGroundColorType(ax::ui::Layout::BackGroundColorType::SOLID);
        container->setBackGroundColor(ax::Color3B(28, 24, 20));
        container->setBackGroundColorOpacity(235);
    }

    auto* scrollView = ax::ui::ScrollView::create();
    scrollView->setClippingType(ax::ui::Layout::ClippingType::SCISSOR);
    scrollView->setDirection(ax::ui::ScrollView::Direction::VERTICAL);
    scrollView->setAnchorPoint(ax::Vec2::ZERO);
    scrollView->setPosition(ax::Vec2::ZERO);
    scrollView->setContentSize(ax::Vec2(boxW, boxH));
    scrollView->setBounceEnabled(true);
    scrollView->setScrollBarEnabled(true);
    scrollView->setScrollBarAutoHideEnabled(true);
    scrollView->setTouchEnabled(true);

    const float padX = 18.0f;
    const float padY = 14.0f;
    const float itemGap = 10.0f;
    const float textW = std::max(40.0f, boxW - padX * 2.0f - (m_showCloseBtn ? 36.0f : 0.0f));

    const ax::Color3B headingColor = m_showBg ? ax::Color3B(0xFF, 0xDF, 0x7E) : ax::Color3B(0x7A, 0x22, 0x0E);
    const ax::Color3B bodyColor    = m_showBg ? ax::Color3B(0xF0, 0xEA, 0xDC) : ax::Color3B(0x3B, 0x23, 0x14);

    std::vector<ax::Label*> labels;
    labels.reserve(blocks.size());
    float totalTextHeight = padY * 2.0f;

    for (const auto& blk : blocks) {
        if (blk.text.empty()) continue;
        const float fontSize = blk.isHeading ? 24.0f : 20.0f;
        auto* lbl = ax::Label::createWithSystemFont(
            blk.text, "Arial", fontSize, ax::Vec2(textW, 0.0f),
            ax::TextHAlignment::LEFT, ax::TextVAlignment::TOP);
        if (!lbl) continue;
        lbl->setColor(blk.isHeading ? headingColor : bodyColor);
        if (blk.isHeading) {
            lbl->enableBold();
        }
        lbl->setAnchorPoint(ax::Vec2(0.0f, 1.0f));
        if (!labels.empty()) totalTextHeight += itemGap;
        totalTextHeight += lbl->getContentSize().height;
        labels.push_back(lbl);
    }

    const float innerH = std::max(boxH, totalTextHeight);
    scrollView->setInnerContainerSize(ax::Vec2(boxW, innerH));

    float cursorY = innerH - padY;
    for (auto* lbl : labels) {
        lbl->setPosition(ax::Vec2(padX, cursorY));
        cursorY -= (lbl->getContentSize().height + itemGap);
        scrollView->addChild(lbl);
    }
    scrollView->jumpToTop();

    // Support smooth desktop mouse-wheel scrolling over the notice region
    if (auto* mouseListener = ax::EventListenerMouse::create()) {
        mouseListener->onMouseScroll = [scrollView](ax::EventMouse* event) -> bool {
            if (!event || !scrollView->isVisible()) return false;
            const ax::Vec2 localPt = scrollView->convertToNodeSpace(event->getLocationInView());
            const ax::Vec2 sz      = scrollView->getContentSize();
            if (localPt.x < 0.0f || localPt.y < 0.0f || localPt.x > sz.width || localPt.y > sz.height) {
                return false;
            }
            auto* inner = scrollView->getInnerContainer();
            if (!inner) return false;
            const float viewH = scrollView->getContentSize().height;
            const float inH   = inner->getContentSize().height;
            if (inH <= viewH + 0.5f) return false;
            const float minY = viewH - inH;
            const float step = event->getScrollY() * 36.0f;
            const float nextY = std::clamp(inner->getPositionY() - step, minY, 0.0f);
            inner->setPositionY(nextY);
            return true;
        };
        director->getEventDispatcher()->addEventListenerWithSceneGraphPriority(mouseListener, scrollView);
    }

    container->addChild(scrollView, 1);

    if (m_showCloseBtn) {
        auto* closeBtn = ax::ui::Text::create("[X]", "Arial", 22);
        if (closeBtn) {
            closeBtn->setColor(ax::Color3B(0xFF, 0xD5, 0x4F));
            closeBtn->setAnchorPoint(ax::Vec2(1.0f, 1.0f));
            closeBtn->setPosition(ax::Vec2(boxW - 8.0f, boxH - 6.0f));
            closeBtn->setTouchEnabled(true);
            closeBtn->addClickEventListener([](ax::Object*) {
                ZYWebViewWin32::getInstance()->removeWebView();
            });
            container->addChild(closeBtn, 2);
        }
    }

    scene->addChild(container, kOverlayLocalZOrder);
#else
    (void)blocks;
#endif
}

void ZYWebViewWin32::detachInSceneOverlay() {
#if defined(GCLIENT_USE_COCOS2DX) && !defined(GCLIENT_STANDALONE_BUILD)
    ax::Director* director = ax::Director::getInstance();
    if (!director) return;
    ax::Scene* scene = director->getRunningScene();
    if (!scene) return;
    while (ax::Node* existing = scene->getChildByName(kOverlayNodeName)) {
        existing->removeFromParentAndCleanup(true);
    }
#endif
}

void ZYWebViewWin32::removeWebView() {
    m_requestGen.fetch_add(1, std::memory_order_acq_rel);
    m_visible.store(false, std::memory_order_release);
    m_pendingEvents.clear();
    m_lastHtml.clear();
    detachInSceneOverlay();
#ifdef _WIN32
    if (m_hostHwnd) {
        if (::IsWindow(m_hostHwnd)) {
            ::DestroyWindow(m_hostHwnd);
        }
        m_hostHwnd = nullptr;
    }
#endif
}

void ZYWebViewWin32::onParentResized(int clientWidth, int clientHeight) {
#if defined(_WIN32) && defined(GCLIENT_ENABLE_WEBVIEW2)
    if (clientWidth <= 0 || clientHeight <= 0) {
        return;
    }
    if (m_visible.load(std::memory_order_acquire) && m_hostHwnd && ::IsWindow(m_hostHwnd)) {
        ::MoveWindow(m_hostHwnd, m_x, m_y, m_width, m_height, TRUE);
    }
#else
    (void)clientWidth;
    (void)clientHeight;
#endif
}

void ZYWebViewWin32::onParentDestroyed() {
    m_requestGen.fetch_add(1, std::memory_order_acq_rel);
    m_visible.store(false, std::memory_order_release);
    m_pendingEvents.clear();
#ifdef _WIN32
    // Child HWNDs are automatically destroyed by Win32 when the parent HWND is destroyed.
    m_hostHwnd = nullptr;
    m_parentHwnd = nullptr;
#endif
}

void ZYWebViewWin32::shutdown() {
    m_shuttingDown.store(true, std::memory_order_release);
    removeWebView();
#ifdef _WIN32
    m_parentHwnd = nullptr;
#endif
}

} // namespace gclient::ui
