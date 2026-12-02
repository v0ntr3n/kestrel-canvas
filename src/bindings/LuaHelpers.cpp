// ============================================================================
// LuaHelpers.cpp — Axmol v2.11.5 LTS (x64 C++20) Port
//
// Bridges Kestrel-Canvas Lua helpers, asset loader hooks (PbGuiLoader,
// XmlbArmatureLoader, PlistbLoader), Spine 4.2 SkeletonAnimation (SpineLuaAnimation),
// RichText, UI widget 2.2.6 extensions, NetworkResilienceHook, and clean
// soft-restart callback/timer reset onto Axmol using LuaBindTemplates.h.
// ============================================================================

#include "bindings/LuaHelpers.h"
#include "bindings/LuaBindingsRegistry.h"
#include "bindings/LuaHttpAndCrypto.h"
#include "bindings/NetworkResilienceHook.h"

#include "assets/BtDecryptHook.h"
#include "assets/PbGuiLoader.h"
#include "assets/PlistbLoader.h"
#include "assets/SpineJsonCompat.h"
#include "assets/XmlbArmatureLoader.h"
#include "compat/Axmol226Compat.h"
#include "diagnostics/CrashAndTelemetry.h"

#include "ui/CocosGUI.h"
#include "ui/UIRichText.h"
#include "ui/UIScale9Sprite.h"
#include "cocostudio/CocoStudio.h"
#include "spine/SkeletonAnimation.h"
#include "spine/spine.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
}
#include "tolua++.h"
#include "lua-bindings/manual/tolua_fix.h"
#include "bindings/LuaBindTemplates.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

USING_NS_CC;

namespace {

namespace lb = gclient::lua_bind;

template <typename T, lb::FixedName Tag>
struct TypeTagEntry {};

template <typename... Entries>
struct RuntimeTypeTable;

template <>
struct RuntimeTypeTable<> {
    static const char* match(ax::Object*) noexcept { return "ax.Object"; }
};

template <typename T, lb::FixedName Tag, typename... Rest>
struct RuntimeTypeTable<TypeTagEntry<T, Tag>, Rest...> {
    static const char* match(ax::Object* obj) noexcept {
        return dynamic_cast<T*>(obj) ? Tag.c_str() : RuntimeTypeTable<Rest...>::match(obj);
    }
};

const char* inferRuntimeToluaType(ax::Object* obj) {
    if (!obj) return "ax.Object";
    using Table = RuntimeTypeTable<
        TypeTagEntry<spine::SkeletonAnimation, "SpineLuaAnimation">,
        TypeTagEntry<ax::ui::RichText, "RichText">,
        TypeTagEntry<ax::ui::RichElementText, "RichElementText">,
        TypeTagEntry<ax::ui::RichElementImage, "RichElementImage">,
        TypeTagEntry<ax::ui::RichElementCustomNode, "RichElementCustomNode">,
        TypeTagEntry<ax::ui::RichElementNewLine, "RichElementNewLine">,
        TypeTagEntry<ax::ui::TouchGroup, "TouchGroup">,
        TypeTagEntry<ax::ui::Button, "axui.Button">,
        TypeTagEntry<ax::ui::ImageView, "axui.ImageView">,
        TypeTagEntry<ax::ui::Text, "axui.Text">,
        TypeTagEntry<ax::ui::TextAtlas, "axui.TextAtlas">,
        TypeTagEntry<ax::ui::TextBMFont, "axui.TextBMFont">,
        TypeTagEntry<ax::ui::LoadingBar, "axui.LoadingBar">,
        TypeTagEntry<ax::ui::CheckBox, "axui.CheckBox">,
        TypeTagEntry<ax::ui::Slider, "axui.Slider">,
        TypeTagEntry<ax::ui::TextField, "axui.TextField">,
        TypeTagEntry<ax::ui::RadioButton, "axui.RadioButton">,
        TypeTagEntry<ax::ui::RadioButtonGroup, "axui.RadioButtonGroup">,
        TypeTagEntry<ax::ui::AbstractCheckButton, "axui.AbstractCheckButton">,
        TypeTagEntry<ax::ui::EditBox, "axui.EditBox">,
        TypeTagEntry<ax::ui::TabHeader, "axui.TabHeader">,
        TypeTagEntry<ax::ui::TabControl, "axui.TabControl">,
        TypeTagEntry<ax::ui::HBox, "axui.HBox">,
        TypeTagEntry<ax::ui::VBox, "axui.VBox">,
        TypeTagEntry<ax::ui::RelativeBox, "axui.RelativeBox">,
        TypeTagEntry<ax::ui::ListView, "axui.ListView">,
        TypeTagEntry<ax::ui::PageView, "axui.PageView">,
        TypeTagEntry<ax::ui::ScrollView, "axui.ScrollView">,
        TypeTagEntry<ax::ui::Layout, "axui.Layout">,
        TypeTagEntry<ax::ui::Widget, "axui.Widget">,
        TypeTagEntry<ax::ui::Scale9Sprite, "axui.Scale9Sprite">,
        TypeTagEntry<cocostudio::Armature, "ccs.Armature">,
        TypeTagEntry<cocostudio::Bone, "ccs.Bone">,
        TypeTagEntry<cocostudio::Skin, "ccs.Skin">,
        TypeTagEntry<ax::Label, "ax.Label">,
        TypeTagEntry<ax::SpriteBatchNode, "ax.SpriteBatchNode">,
        TypeTagEntry<ax::Sprite, "ax.Sprite">,
        TypeTagEntry<ax::DrawNode, "ax.DrawNode">,
        TypeTagEntry<ax::Layer, "ax.Layer">,
        TypeTagEntry<ax::Node, "ax.Node">>;
    return Table::match(obj);
}

template <typename T>
inline void pushAxObj(lua_State* L, T* obj, const char* explicitType = nullptr) {
    if (!obj) {
        lua_pushnil(L);
        return;
    }
    const char* tname = (explicitType && *explicitType)
        ? explicitType
        : inferRuntimeToluaType(static_cast<ax::Object*>(obj));
    lb::pushAxObject(L, obj, tname);
}

inline void releaseEngineScriptHandler(int& handler) {
    if (handler != 0) {
        if (auto* mgr = ax::ScriptEngineManager::getInstance()) {
            if (auto* eng = mgr->getScriptEngine()) {
                eng->removeScriptHandler(handler);
            }
        }
        handler = 0;
    }
}

bool readLuaColor3B(lua_State* L, int idx, ax::Color3B& out) {
    const int absIdx = lb::toAbsIndex(L, idx);
    if (lua_istable(L, absIdx)) {
        auto chan = [&](const char* k) -> uint8_t {
            lua_getfield(L, absIdx, k);
            const int v = static_cast<int>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            return static_cast<uint8_t>(std::clamp(v, 0, 255));
        };
        out = ax::Color3B(chan("r"), chan("g"), chan("b"));
        return true;
    }
    if (auto* ptr = static_cast<ax::Color3B*>(tolua_tousertype(L, absIdx, nullptr))) {
        out = *ptr;
        return true;
    }
    return false;
}

bool readLuaVec2(lua_State* L, int idx, ax::Vec2& out) {
    const int absIdx = lb::toAbsIndex(L, idx);
    if (lua_istable(L, absIdx)) {
        auto comp = [&](const char* k1, const char* k2, int arrIdx) -> float {
            lua_getfield(L, absIdx, k1);
            if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_getfield(L, absIdx, k2); }
            if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_rawgeti(L, absIdx, arrIdx); }
            const float v = static_cast<float>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            return v;
        };
        out.x = comp("x", "width", 1);
        out.y = comp("y", "height", 2);
        return true;
    }
    if (auto* ptr = static_cast<ax::Vec2*>(tolua_tousertype(L, absIdx, nullptr))) {
        out = *ptr;
        return true;
    }
    return false;
}

bool readLuaRect(lua_State* L, int idx, ax::Rect& out) {
    if (idx > 0 && (lua_gettop(L) < idx || lua_isnil(L, idx))) return false;
    const int absIdx = lb::toAbsIndex(L, idx);
    if (lua_istable(L, absIdx)) {
        auto getNum = [&](int tblIdx, const char* k, int arrIdx, float& dst) -> bool {
            lua_getfield(L, tblIdx, k);
            if (lua_isnil(L, -1) && arrIdx > 0) { lua_pop(L, 1); lua_rawgeti(L, tblIdx, arrIdx); }
            const bool ok = lua_isnumber(L, -1) != 0;
            if (ok) dst = static_cast<float>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            return ok;
        };
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool hasOrigin = getNum(absIdx, "x", 1, x) && getNum(absIdx, "y", 2, y);
        bool hasSize   = getNum(absIdx, "width", 3, w) && getNum(absIdx, "height", 4, h);
        if (!hasOrigin) {
            lua_getfield(L, absIdx, "origin");
            if (lua_istable(L, -1)) {
                const int oIdx = lua_gettop(L);
                hasOrigin = getNum(oIdx, "x", 1, x) && getNum(oIdx, "y", 2, y);
            }
            lua_pop(L, 1);
        }
        if (!hasSize) {
            lua_getfield(L, absIdx, "size");
            if (lua_istable(L, -1)) {
                const int sIdx = lua_gettop(L);
                hasSize = getNum(sIdx, "width", 1, w) && getNum(sIdx, "height", 2, h);
            }
            lua_pop(L, 1);
        }
        if (hasOrigin || hasSize) {
            out = ax::Rect(x, y, w, h);
            return true;
        }
        return false;
    }
    if (auto* ptr = static_cast<ax::Rect*>(tolua_tousertype(L, absIdx, nullptr))) {
        out = *ptr;
        return true;
    }
    return false;
}

int callOriginalMethod(lua_State* L) {
    if (!lua_isfunction(L, lua_upvalueindex(1))) return 0;
    const int nargs = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L);
}

void registerToluaClass(
    lua_State* L,
    const char* className,
    const char* baseName,
    std::span<const luaL_Reg> funcs)
{
    tolua_usertype(L, className);
    tolua_cclass(L, className, className, baseName, nullptr);
    if (!funcs.empty()) {
        tolua_beginmodule(L, className);
        for (const auto& f : funcs) {
            if (f.name && f.func) tolua_function(L, f.name, f.func);
        }
        tolua_endmodule(L);
    }
}

std::mutex                      g_luaFuncsNamesMutex;
std::unordered_set<std::string> g_registeredLuaFuncNames;

std::mutex       g_timerTrackerMutex;
CTimer*          g_sharedTimerInstance = nullptr;
std::vector<int> g_pendingTimerLuaRefs;

} // namespace

// ============================================================================
// CLuaFuncs & CTimer
// ============================================================================

CLuaFuncs* CLuaFuncs::sharedLuaFuncs() {
    static CLuaFuncs* s_ins = new CLuaFuncs();
    return s_ins;
}

CLuaFuncs::~CLuaFuncs() = default;

void CLuaFuncs::addHandler(const char* name, int luaFuncRef) {
    if (!name) return;
    removeHandler(name);
    if (luaFuncRef != 0) {
        m_handlers[name] = luaFuncRef;
        std::lock_guard<std::mutex> lock(g_luaFuncsNamesMutex);
        g_registeredLuaFuncNames.insert(name);
    }
}

void CLuaFuncs::removeHandler(const char* name) {
    if (!name) return;
    {
        std::lock_guard<std::mutex> lock(g_luaFuncsNamesMutex);
        g_registeredLuaFuncNames.erase(name);
    }
    auto it = m_handlers.find(name);
    if (it != m_handlers.end()) {
        int ref = it->second;
        releaseEngineScriptHandler(ref);
        m_handlers.erase(it);
    }
}

int CLuaFuncs::call(const char* name, const std::list<ax::LuaValue>& args) {
    if (!name) return 0;
    auto it = m_handlers.find(name);
    if (it == m_handlers.end()) return 0;
    auto* eng = ax::LuaEngine::getInstance();
    auto* stack = eng ? eng->getLuaStack() : nullptr;
    if (!stack) return 0;
    for (const auto& v : args) stack->pushLuaValue(v);
    return stack->executeFunctionByHandler(it->second, static_cast<int>(args.size()));
}

CTimer* CTimer::sharedTimer() {
    std::lock_guard<std::mutex> lock(g_timerTrackerMutex);
    if (!g_sharedTimerInstance) g_sharedTimerInstance = new CTimer();
    return g_sharedTimerInstance;
}

CTimer::~CTimer() = default;

void CTimer::addEvent(int delaySeconds, int luaFuncRef) {
    if (luaFuncRef == 0) return;
    {
        std::lock_guard<std::mutex> trackLock(g_timerTrackerMutex);
        g_pendingTimerLuaRefs.push_back(luaFuncRef);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_events.push_back(Event{std::time(nullptr) + (std::max)(0, delaySeconds), luaFuncRef});
}

void CTimer::update(float /*dt*/) {
    std::vector<int> readyRefs;
    const std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_events.begin(); it != m_events.end();) {
            if (now >= it->fireAt) {
                readyRefs.push_back(it->luaFuncRef);
                it = m_events.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (readyRefs.empty()) return;
    {
        std::lock_guard<std::mutex> trackLock(g_timerTrackerMutex);
        for (int ref : readyRefs) {
            auto found = std::find(g_pendingTimerLuaRefs.begin(), g_pendingTimerLuaRefs.end(), ref);
            if (found != g_pendingTimerLuaRefs.end()) g_pendingTimerLuaRefs.erase(found);
        }
    }
    auto* eng = ax::LuaEngine::getInstance();
    if (auto* stack = eng ? eng->getLuaStack() : nullptr) {
        for (int ref : readyRefs) {
            stack->executeFunctionByHandler(ref, 0);
            stack->removeScriptHandler(ref);
        }
    }
}

// ============================================================================
// CCStrokeLabel & SpriteBlur
// ============================================================================

CCStrokeLabel* CCStrokeLabel::create(const char* text, const char* fontName, int fontSize) {
    auto* ret = new CCStrokeLabel();
    const std::string txt = text ? text : "";
    const std::string fn  = (fontName && *fontName) ? fontName : "Arial";
    const float fs = static_cast<float>(fontSize > 0 ? fontSize : 20);

    bool ok = false;
    if (ax::FileUtils::getInstance()->isFileExist(fn)) {
        ok = ret->initWithTTF(txt, fn, fs);
    } else {
        ret->setSystemFontName(fn);
        ret->setSystemFontSize(fs);
        ret->setString(txt);
        ok = true;
    }
    if (ok) {
        ret->autorelease();
        return ret;
    }
    delete ret;
    return nullptr;
}

void CCStrokeLabel::setStroke(unsigned int strokeSize, ax::Color4B color) {
    if (strokeSize > 0) enableOutline(color, static_cast<int>(strokeSize));
    else disableEffect(ax::LabelEffect::OUTLINE);
}

void CCStrokeLabel::setContrast(float /*contrast*/) {}

SpriteBlur* SpriteBlur::create(const char* filename) {
    auto* ret = new SpriteBlur();
    const std::string resolved = filename ? gclient::compat::ResolveConvertedAssetPath(filename) : std::string();
    if ((!resolved.empty() && ret->initWithFile(resolved)) || ret->init()) {
        ret->autorelease();
        return ret;
    }
    delete ret;
    return nullptr;
}

SpriteBlur* SpriteBlur::createWithTexture(ax::Texture2D* texture) {
    auto* ret = new SpriteBlur();
    if ((texture && ret->initWithTexture(texture, ax::Rect(0.0f, 0.0f,
            texture->getContentSize().width, texture->getContentSize().height))) ||
        ret->init()) {
        ret->autorelease();
        return ret;
    }
    delete ret;
    return nullptr;
}

bool SpriteBlur::initWithTexture(ax::Texture2D* texture, const ax::Rect& rect) {
    return ax::Sprite::initWithTexture(texture, rect, false);
}

void SpriteBlur::initProgram() {}
void SpriteBlur::setBlurSize(float size) { m_blurSize = size; }
void SpriteBlur::listenBack2Foreground(ax::Object* /*obj*/) {}

// ============================================================================
// Lua Extension Entry Points (HTTP/Crypto)
// ============================================================================

extern "C" int luaopen_lua_extensions(lua_State* L) {
    gclient::bindings::registerLuaHttpAndCrypto(L);
    return 1;
}

// ============================================================================
// Scheduler Tracking, Asset Fallback Hooks & Deferred Async Armature Callbacks
// ============================================================================

namespace {

std::mutex              g_luaScriptEntriesMutex;
std::unordered_set<int> g_activeLuaScriptEntries;

int hook_Scheduler_scheduleScriptFunc(lua_State* L) {
    const int nret = callOriginalMethod(L);
    if (nret >= 1 && lua_isnumber(L, -1)) {
        const int entryId = static_cast<int>(lua_tointeger(L, -1));
        if (entryId > 0) {
            std::lock_guard<std::mutex> lock(g_luaScriptEntriesMutex);
            g_activeLuaScriptEntries.insert(entryId);
        }
    }
    return nret;
}

int hook_Scheduler_unscheduleScriptEntry(lua_State* L) {
    if (lua_isnumber(L, 2)) {
        std::lock_guard<std::mutex> lock(g_luaScriptEntriesMutex);
        g_activeLuaScriptEntries.erase(static_cast<int>(lua_tointeger(L, 2)));
    }
    return callOriginalMethod(L);
}

constexpr size_t kMaxVariantExistCacheEntries = 16384;
std::mutex                            g_variantExistCacheMutex;
uint64_t                              g_variantExistCacheEpoch = 0;
std::unordered_map<std::string, bool> g_variantExistCache;

bool doesAnyVariantExist(const std::string& rawPath) {
    if (rawPath.empty()) return false;
    auto* fu = ax::FileUtils::getInstance();
    if (!fu) return false;

    const std::string norm = gclient::assets::NormalizeAssetPath(rawPath);
    if (norm.empty()) return false;

    const bool     cacheable = !fu->isAbsolutePath(norm);
    const uint64_t curEpoch  = cacheable ? gclient::assets::GetAssetLookupEpoch() : 0;
    if (cacheable) {
        std::lock_guard<std::mutex> lock(g_variantExistCacheMutex);
        if (g_variantExistCacheEpoch != curEpoch) {
            g_variantExistCache.clear();
            g_variantExistCacheEpoch = curEpoch;
        } else if (auto it = g_variantExistCache.find(norm); it != g_variantExistCache.end()) {
            return it->second;
        }
    }

    bool found = fu->isFileExist(norm);
    if (!found) {
        const std::string conv = gclient::compat::ResolveConvertedAssetPath(norm);
        if (conv != norm) {
            found = true; // ResolveConvertedAssetPath only returns conv != norm when conv exists
        }
    }
    if (!found) {
        static constexpr std::pair<std::string_view, const char*> kBinAlts[] = {
            {".xml", ".xmlb"}, {".json", ".pb"}, {".plist", ".plistb"},
        };
        for (const auto& [srcExt, binExt] : kBinAlts) {
            if (norm.ends_with(srcExt) &&
                fu->isFileExist(gclient::assets::ReplaceFileExtension(norm, binExt))) {
                found = true;
                break;
            }
        }
    }

    if (cacheable) {
        std::lock_guard<std::mutex> lock(g_variantExistCacheMutex);
        if (g_variantExistCacheEpoch == curEpoch) {
            if (g_variantExistCache.size() >= kMaxVariantExistCacheEntries) {
                g_variantExistCache.clear();
            }
            g_variantExistCache[norm] = found;
        }
    }
    return found;
}

int hook_FileUtils_isFileExist(lua_State* L) {
    const char* path = lua_tostring(L, 2);
    lua_pushboolean(L, (path && *path && doesAnyVariantExist(path)) ? 1 : 0);
    return 1;
}

int hook_TextureCache_addImage(lua_State* L) {
    const char* path = lua_tostring(L, 2);
    if (!path || !*path) {
        lua_pushnil(L);
        return 1;
    }
    auto* cache = ax::Director::getInstance()->getTextureCache();
    ax::Texture2D* tex = cache ? cache->addImage(gclient::compat::ResolveConvertedAssetPath(path)) : nullptr;
    pushAxObj(L, tex, "ax.Texture2D");
    return 1;
}

int hook_TextureCache_removeTextureForKey(lua_State* L) {
    if (const char* key = lua_tostring(L, 2); key && *key) {
        if (auto* cache = ax::Director::getInstance()->getTextureCache()) {
            cache->removeTextureForKey(key);
            const std::string resolved = gclient::compat::ResolveConvertedAssetPath(key);
            if (resolved != key) cache->removeTextureForKey(resolved);
        }
    }
    return 0;
}

int hook_TextureCache_getTextureForKey(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    const char* key = lua_tostring(L, arg);
    if (!key || !*key) {
        lua_pushnil(L);
        return 1;
    }
    auto* dir = ax::Director::getInstance();
    auto* cache = dir ? dir->getTextureCache() : nullptr;
    if (!cache) {
        lua_pushnil(L);
        return 1;
    }
    ax::Texture2D* tex = cache->getTextureForKey(key);
    if (!tex) {
        const std::string resolved = gclient::compat::ResolveConvertedAssetPath(key);
        if (resolved != key) {
            tex = cache->getTextureForKey(resolved);
        }
    }
    if (!tex) {
        for (const auto& cand : gclient::assets::PlistbLoader::BuildTextureCandidatePaths(key)) {
            const std::string resolved = gclient::compat::ResolveConvertedAssetPath(cand);
            tex = cache->getTextureForKey(resolved);
            if (tex) break;
        }
    }
    pushAxObj(L, tex, "ax.Texture2D");
    return 1;
}

int hook_SpriteFrameCache_addSpriteFrames(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    const char* plist = lua_tostring(L, arg);
    if (!plist || !*plist) return 0;

    auto* fu = ax::FileUtils::getInstance();
    auto* tc = ax::Director::getInstance() ? ax::Director::getInstance()->getTextureCache() : nullptr;

    ax::Texture2D* explicitTex = nullptr;
    std::string resolvedTexPath;
    if (lua_gettop(L) >= arg + 1) {
        const int texArgType = lua_type(L, arg + 1);
        if (texArgType == LUA_TUSERDATA || texArgType == LUA_TTABLE) {
            explicitTex = lb::getAxObject<ax::Texture2D>(L, arg + 1);
        } else if (texArgType == LUA_TSTRING) {
            const char* rawTex = lua_tostring(L, arg + 1);
            if (rawTex && *rawTex) {
                for (const auto& cand : gclient::assets::PlistbLoader::BuildTextureCandidatePaths(rawTex)) {
                    const std::string resolved = gclient::compat::ResolveConvertedAssetPath(cand);
                    if (fu && fu->isFileExist(resolved)) {
                        resolvedTexPath = resolved;
                        if (tc) explicitTex = tc->addImage(resolved);
                        break;
                    }
                }
                if (resolvedTexPath.empty()) {
                    resolvedTexPath = gclient::compat::ResolveConvertedAssetPath(rawTex);
                }
            }
        }
    }

    if (gclient::assets::PlistbLoader::AddSpriteFramesWithBinary(plist, explicitTex)) {
        return 0;
    }

    const std::string resolvedPlist = gclient::compat::ResolveConvertedAssetPath(plist);
    if (fu && fu->isFileExist(resolvedPlist) && resolvedPlist.ends_with(".plist")) {
        auto* sfc = ax::SpriteFrameCache::getInstance();
        if (sfc) {
            if (explicitTex) {
                sfc->addSpriteFramesWithFile(resolvedPlist, explicitTex);
            } else if (!resolvedTexPath.empty()) {
                sfc->addSpriteFramesWithFile(resolvedPlist, resolvedTexPath);
            } else {
                sfc->addSpriteFramesWithFile(resolvedPlist);
            }
        }
    }
    return 0;
}

int hook_SpriteFrameCache_removeSpriteFramesFromFile(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    if (const char* plist = lua_tostring(L, arg); plist && *plist) {
        (void)gclient::assets::PlistbLoader::RemoveSpriteFramesWithBinary(plist);
        const std::string resolved = gclient::compat::ResolveConvertedAssetPath(plist);
        if (ax::FileUtils::getInstance()->isFileExist(resolved)) {
            ax::SpriteFrameCache::getInstance()->removeSpriteFramesFromFile(resolved);
        }
    }
    return 0;
}

int hook_SpriteFrameCache_getSpriteFrameByName(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    if (lua_gettop(L) < arg || lua_isnil(L, arg)) {
        lua_pushnil(L);
        return 1;
    }
    const char* name = lua_tostring(L, arg);
    if (!name || !*name) {
        lua_pushnil(L);
        return 1;
    }
    auto* sfc = ax::SpriteFrameCache::getInstance();
    if (!sfc) {
        lua_pushnil(L);
        return 1;
    }
    ax::SpriteFrame* sf = sfc->getSpriteFrameByName(name);
    if (!sf) {
        const char* strippedHash = (*name == '#') ? (name + 1) : name;
        if (strippedHash != name && *strippedHash) {
            sf = sfc->getSpriteFrameByName(strippedHash);
        }
        if (!sf && *strippedHash) {
            const std::string norm = gclient::assets::NormalizeAssetPath(strippedHash);
            if (!norm.empty() && norm != strippedHash) {
                sf = sfc->getSpriteFrameByName(norm);
            }
            if (!sf && norm.starts_with("res/")) {
                const std::string withoutRes = norm.substr(4);
                if (!withoutRes.empty()) {
                    sf = sfc->getSpriteFrameByName(withoutRes);
                }
            }
        }
    }
    pushAxObj(L, sf, "ax.SpriteFrame");
    return 1;
}

int hook_GUIReader_widgetFromJsonFile(lua_State* L) {
    const char* fileName = lua_tostring(L, 2);
    if (!fileName || !*fileName) {
        lua_pushnil(L);
        return 1;
    }
    if (ax::ui::Widget* w = gclient::assets::PbGuiLoader::WidgetFromPbFile(fileName)) {
        pushAxObj(L, w);
        return 1;
    }
    return callOriginalMethod(L);
}

int hook_SceneReader_createNodeWithSceneFile(lua_State* L) {
    if (const char* fileName = lua_tostring(L, 2); fileName && *fileName) {
        if (ax::Node* n = gclient::assets::PbGuiLoader::SceneFromPbFile(fileName)) {
            pushAxObj(L, n, "ax.Node");
            return 1;
        }
    }
    return callOriginalMethod(L);
}

class DeferredArmatureAsyncCallback;
std::vector<DeferredArmatureAsyncCallback*> g_pendingArmatureCallbacks;

class DeferredArmatureAsyncCallback final : public ax::Object {
public:
    explicit DeferredArmatureAsyncCallback(int luaHandler) : m_luaHandler(luaHandler) {
        g_pendingArmatureCallbacks.push_back(this);
        ensureOnScheduler();
    }

    ~DeferredArmatureAsyncCallback() override {
        g_pendingArmatureCallbacks.erase(
            std::remove(g_pendingArmatureCallbacks.begin(), g_pendingArmatureCallbacks.end(), this),
            g_pendingArmatureCallbacks.end());
        releaseEngineScriptHandler(m_luaHandler);
    }

    void ensureOnScheduler() {
        if (auto* dir = ax::Director::getInstance()) {
            if (auto* sched = dir->getScheduler()) {
                if (!sched->isScheduled(AX_SCHEDULE_SELECTOR(DeferredArmatureAsyncCallback::onFire), this)) {
                    sched->schedule(AX_SCHEDULE_SELECTOR(DeferredArmatureAsyncCallback::onFire),
                                    this, 0.0f, 0u, 0.0f, false);
                }
            }
        }
    }

    void cancelAndRelease() {
        unscheduleSelf();
        releaseEngineScriptHandler(m_luaHandler);
        release();
    }

    void onFire(float /*dt*/) {
        unscheduleSelf();
        const int handler = m_luaHandler;
        m_luaHandler = 0;
        if (handler != 0) {
            if (auto* eng = ax::LuaEngine::getInstance()) {
                if (auto* stack = eng->getLuaStack()) {
                    stack->pushFloat(1.0f);
                    stack->executeFunctionByHandler(handler, 1);
                    stack->removeScriptHandler(handler);
                }
            }
        }
        release();
    }

private:
    void unscheduleSelf() {
        if (auto* dir = ax::Director::getInstance()) {
            if (auto* sched = dir->getScheduler()) sched->unscheduleAllForTarget(this);
        }
    }

    int m_luaHandler = 0;
};

bool loadArmatureWithXmlbFallback(const char* imagePath, const char* plistPath, const char* configPath) {
    if (!configPath || !*configPath) return false;
    const std::string resolvedImg   = imagePath ? gclient::compat::ResolveConvertedAssetPath(imagePath) : std::string();
    const std::string resolvedPlist = plistPath ? gclient::compat::ResolveConvertedAssetPath(plistPath) : std::string();

    if (gclient::assets::XmlbArmatureLoader::AddDataFromXmlbFile(resolvedImg, resolvedPlist, configPath)) {
        return true;
    }
    auto* fu = ax::FileUtils::getInstance();
    if (fu && fu->isFileExist(configPath)) {
        auto* mgr = cocostudio::ArmatureDataManager::getInstance();
        if (!resolvedImg.empty() && !resolvedPlist.empty()) {
            mgr->addArmatureFileInfo(resolvedImg, resolvedPlist, configPath);
        } else {
            mgr->addArmatureFileInfo(configPath);
        }
        return true;
    }
    return false;
}

int hook_addArmatureFileInfo(lua_State* L) {
    const int argc = lua_gettop(L) - 1;
    if (argc == 1) loadArmatureWithXmlbFallback(nullptr, nullptr, lua_tostring(L, 2));
    else if (argc >= 3) loadArmatureWithXmlbFallback(lua_tostring(L, 2), lua_tostring(L, 3), lua_tostring(L, 4));
    return 0;
}

int hook_addArmatureFileInfoAsync(lua_State* L) {
    const int argc = lua_gettop(L) - 1;
    int funcIdx = 0;
    if (argc == 2) {
        loadArmatureWithXmlbFallback(nullptr, nullptr, lua_tostring(L, 2));
        funcIdx = 3;
    } else if (argc >= 4) {
        loadArmatureWithXmlbFallback(lua_tostring(L, 2), lua_tostring(L, 3), lua_tostring(L, 4));
        funcIdx = 5;
    }
    if (funcIdx > 0 && lua_isfunction(L, funcIdx)) {
        if (const int handler = toluafix_ref_function(L, funcIdx, 0); handler != 0) {
            new DeferredArmatureAsyncCallback(handler);
        }
    }
    return 0;
}

int hook_removeArmatureFileInfo(lua_State* L) {
    if (const char* configPath = lua_tostring(L, 2); configPath && *configPath) {
        auto* mgr = cocostudio::ArmatureDataManager::getInstance();
        const std::string norm = gclient::assets::NormalizeAssetPath(configPath);
        const std::string xmlb = gclient::assets::ReplaceFileExtension(norm, ".xmlb");
        mgr->removeArmatureFileInfo(norm);
        if (xmlb != norm) mgr->removeArmatureFileInfo(xmlb);
    }
    return 0;
}

int hook_ArmatureAnimation_setMovementLoopByName(lua_State* L) {
    auto* anim = lb::getAxObject<cocostudio::ArmatureAnimation>(L, 1);
    const char* movName = lua_tostring(L, 2);
    if (anim && movName && anim->getAnimationData()) {
        if (auto* mov = anim->getAnimationData()->getMovement(movName)) {
            mov->loop = (lua_toboolean(L, 3) != 0);
        }
    }
    return 0;
}

int hook_ArmatureAnimation_stop(lua_State* L) {
    if (auto* anim = lb::getAxObject<cocostudio::ArmatureAnimation>(L, 1)) {
        anim->stop();
    }
    return 0;
}

int hook_ArmatureAnimation_pause(lua_State* L) {
    if (auto* anim = lb::getAxObject<cocostudio::ArmatureAnimation>(L, 1)) {
        anim->pause();
    }
    return 0;
}

int hook_ArmatureAnimation_resume(lua_State* L) {
    if (auto* anim = lb::getAxObject<cocostudio::ArmatureAnimation>(L, 1)) {
        anim->resume();
    }
    return 0;
}

int hook_ArmatureAnimation_playWithIndex(lua_State* L) {
    tolua_Error err{};
    auto* self = lb::getAxObject<cocostudio::ArmatureAnimation>(L, 1, "ccs.ArmatureAnimation");
    if (!self) {
        if (!tolua_isusertype(L, 1, "ccs.ArmatureAnimation", 0, &err)) {
            tolua_error(L, "#ferror in function 'ccs.ArmatureAnimation:playWithIndex'.", &err);
            return 0;
        }
        return luaL_error(L, "invalid 'self' in function 'ccs.ArmatureAnimation:playWithIndex'");
    }

    lb::ArmaturePlayWithIndexArgs args{};
    char errBuf[256]{};
    if (!lb::parseArmaturePlayWithIndexArgs(L, args, errBuf, sizeof(errBuf))) {
        return luaL_error(L, "%s", errBuf);
    }

    auto* animData = self->getAnimationData();
    if (!animData || args.animationIndex < 0 ||
        static_cast<size_t>(args.animationIndex) >= animData->movementNames.size()) {
        return 0;
    }

    self->playWithIndex(args.animationIndex, args.durationTo, args.loop);
    return 0;
}

int hook_Armature_create(lua_State* L) {
    const int argc = lua_gettop(L) - 1;
    ax::extension::GClientArmature* arm = nullptr;
    if (argc <= 0) {
        arm = ax::extension::GClientArmature::create();
    } else if (argc == 1) {
        const char* name = lua_tostring(L, 2);
        arm = (name && *name) ? ax::extension::GClientArmature::create(name)
                              : ax::extension::GClientArmature::create();
    } else {
        const char* name = lua_tostring(L, 2);
        auto* parentBone = lb::getAxObject<cocostudio::Bone>(L, 3);
        arm = ax::extension::GClientArmature::create(name ? name : "", parentBone);
    }
    pushAxObj(L, arm, "ccs.Armature");
    return 1;
}

int hook_Director_getCurrentTime(lua_State* L) {
    using namespace std::chrono;
    lua_pushnumber(L, static_cast<lua_Number>(duration<double>(steady_clock::now().time_since_epoch()).count()));
    return 1;
}

// --- Unified Safe Sprite & Scale9Sprite Creation Templates ---
template <typename NodeT, lb::FixedName Tag>
int hookCreateSpriteLike(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    if (lua_gettop(L) >= arg && !lua_isnil(L, arg)) {
        if (const char* rawPath = lua_tostring(L, arg); rawPath && *rawPath) {
            ax::Rect r2 = ax::Rect::ZERO, r3 = ax::Rect::ZERO;
            const bool hasR2 = readLuaRect(L, arg + 1, r2);
            const bool hasR3 = readLuaRect(L, arg + 2, r3);
            const std::string resolved = gclient::compat::ResolveConvertedAssetPath(rawPath);
            if (ax::FileUtils::getInstance()->isFileExist(resolved)) {
                NodeT* obj = nullptr;
                if constexpr (std::is_same_v<NodeT, ax::ui::Scale9Sprite>) {
                    if (hasR2 && hasR3) obj = NodeT::create(resolved, r2, r3);
                    else if (hasR2)     obj = NodeT::create(resolved, r2);
                    else                obj = NodeT::create(resolved);
                } else {
                    if (hasR2) obj = NodeT::create(resolved, r2);
                    else       obj = NodeT::create(resolved);
                }
                if (obj) {
                    pushAxObj(L, obj, Tag.c_str());
                    return 1;
                }
            }
            const char* frameKey = (*rawPath == '#') ? (rawPath + 1) : rawPath;
            if (auto* sf = ax::SpriteFrameCache::getInstance()->getSpriteFrameByName(frameKey)) {
                NodeT* obj = nullptr;
                if constexpr (std::is_same_v<NodeT, ax::ui::Scale9Sprite>) {
                    if (hasR2) obj = NodeT::createWithSpriteFrame(sf, r2);
                    else       obj = NodeT::createWithSpriteFrame(sf);
                } else {
                    obj = NodeT::createWithSpriteFrame(sf);
                }
                if (obj) {
                    pushAxObj(L, obj, Tag.c_str());
                    return 1;
                }
            }
        }
    }
    pushAxObj(L, NodeT::create(), Tag.c_str());
    return 1;
}

template <typename NodeT, lb::FixedName Tag, bool FallbackToFile>
int hookCreateWithFrameNameLike(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    if (lua_gettop(L) >= arg && !lua_isnil(L, arg)) {
        if (const char* name = lua_tostring(L, arg); name && *name) {
            auto* sfc = ax::SpriteFrameCache::getInstance();
            const char* strippedHash = (*name == '#') ? (name + 1) : name;
            ax::SpriteFrame* sf = sfc ? sfc->getSpriteFrameByName(name) : nullptr;
            if (!sf && sfc && strippedHash != name && *strippedHash) {
                sf = sfc->getSpriteFrameByName(strippedHash);
            }
            if (sf) {
                if (auto* obj = NodeT::createWithSpriteFrame(sf)) {
                    pushAxObj(L, obj, Tag.c_str());
                    return 1;
                }
            }
            if constexpr (FallbackToFile) {
                if (*strippedHash) {
                    const std::string resolved = gclient::compat::ResolveConvertedAssetPath(strippedHash);
                    if (ax::FileUtils::getInstance()->isFileExist(resolved)) {
                        if (auto* obj = NodeT::create(resolved)) {
                            pushAxObj(L, obj, Tag.c_str());
                            return 1;
                        }
                    }
                }
            }
        }
    }
    pushAxObj(L, NodeT::create(), Tag.c_str());
    return 1;
}

// --- Widget 2.2.6 Node / Child Anchor-Origin / Texture / Stroke Extensions ---
std::string tryMatchSpriteFrameKey(const char* rawPath, bool allowBasenameFallback) {
    if (!rawPath || !*rawPath) return {};
    auto* sfc = ax::SpriteFrameCache::getInstance();
    if (!sfc) return {};

    const char* strippedHash = (*rawPath == '#') ? (rawPath + 1) : rawPath;
    if (!*strippedHash) return {};

    if (sfc->getSpriteFrameByName(strippedHash) != nullptr) {
        return std::string(strippedHash);
    }

    const std::string norm = gclient::assets::NormalizeAssetPath(strippedHash);
    if (!norm.empty() && norm != strippedHash && sfc->getSpriteFrameByName(norm) != nullptr) {
        return norm;
    }

    if (norm.starts_with("res/")) {
        const std::string withoutRes = norm.substr(4);
        if (!withoutRes.empty() && sfc->getSpriteFrameByName(withoutRes) != nullptr) {
            return withoutRes;
        }
    }

    if (allowBasenameFallback) {
        const size_t slash = norm.find_last_of('/');
        if (slash != std::string::npos && slash + 1 < norm.size()) {
            const std::string base = norm.substr(slash + 1);
            if (sfc->getSpriteFrameByName(base) != nullptr) {
                return base;
            }
        }
    }
    return {};
}

ax::ui::Widget::TextureResType resolveWidgetTexArg(
    const char* rawPath,
    int explicitTexType,
    bool hasExplicitType,
    std::string& outPath)
{
    if (!rawPath || !*rawPath) {
        outPath.clear();
        return ax::ui::Widget::TextureResType::LOCAL;
    }
    if (hasExplicitType && explicitTexType == 1) {
        if (std::string plistKey = tryMatchSpriteFrameKey(rawPath, /*allowBasenameFallback=*/true);
            !plistKey.empty()) {
            outPath = std::move(plistKey);
            return ax::ui::Widget::TextureResType::PLIST;
        }
    }
    if (*rawPath != '#') {
        const std::string resolved = gclient::compat::ResolveConvertedAssetPath(rawPath);
        if (ax::FileUtils::getInstance()->isFileExist(resolved)) {
            outPath = resolved;
            return ax::ui::Widget::TextureResType::LOCAL;
        }
        if (std::string plistKey = tryMatchSpriteFrameKey(rawPath, /*allowBasenameFallback=*/true);
            !plistKey.empty()) {
            outPath = std::move(plistKey);
            return ax::ui::Widget::TextureResType::PLIST;
        }
        outPath = resolved;
        return hasExplicitType
            ? static_cast<ax::ui::Widget::TextureResType>(explicitTexType)
            : ax::ui::Widget::TextureResType::LOCAL;
    }

    if (std::string plistKey = tryMatchSpriteFrameKey(rawPath, /*allowBasenameFallback=*/true);
        !plistKey.empty()) {
        outPath = std::move(plistKey);
        return ax::ui::Widget::TextureResType::PLIST;
    }
    outPath = rawPath + 1;
    return ax::ui::Widget::TextureResType::PLIST;
}

// Dedicated container for Cocos2d-x 2.2.6 `Widget:addNode(...)` (`_protectedChildren`):
class WidgetAddNodeOriginContainer final : public ax::ui::Widget {
public:
    static WidgetAddNodeOriginContainer* create(bool trackParentAnchor) {
        auto* ret = new WidgetAddNodeOriginContainer(trackParentAnchor);
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!ax::ui::Widget::init()) return false;
        ignoreContentAdaptWithSize(false);
        setTouchEnabled(false);
        setMouseEnabled(false);
        setFocusEnabled(false);
        setCascadeColorEnabled(true);
        setCascadeOpacityEnabled(true);
        setAnchorPoint(ax::Vec2::ZERO);
        setContentSize(ax::Vec2::ZERO);
        setTag(ax::Node::INVALID_TAG);
        setName("");
        return true;
    }

    void syncOriginWithParent() {
        if (!m_trackParentAnchor || !_parent) return;
        const ax::Vec2 target = _parent->getAnchorPointInPoints();
        if (!getPosition().equals(target)) {
            ax::ProtectedNode::setPosition(target);
        }
    }

    void visit(ax::Renderer* renderer, const ax::Mat4& parentTransform, uint32_t parentFlags) override {
        syncOriginWithParent();
        ax::ui::Widget::visit(renderer, parentTransform, parentFlags);
    }

    const ax::Mat4& getNodeToParentTransform() const override {
        const_cast<WidgetAddNodeOriginContainer*>(this)->syncOriginWithParent();
        return ax::ui::Widget::getNodeToParentTransform();
    }

    void removeChild(ax::Node* child, bool cleanup = true) override {
        this->retain();
        ax::ui::Widget::removeChild(child, cleanup);
        if (_children.empty() && _parent != nullptr && !m_removingSelf) {
            if (auto* protParent = dynamic_cast<ax::ProtectedNode*>(_parent)) {
                m_removingSelf = true;
                protParent->removeProtectedChild(this, true);
            }
        }
        this->release();
    }

private:
    explicit WidgetAddNodeOriginContainer(bool trackParentAnchor)
        : m_trackParentAnchor(trackParentAnchor) {}

    bool m_trackParentAnchor = false;
    bool m_removingSelf      = false;
};

// Dedicated container for Lua `Widget:addChild(...)` on non-`Layout` `ax::ui::Widget`s (Issue #24):
// 1. Places Lua-added children relative to `parent->getAnchorPointInPoints()` without mutating
//    `child->getPosition()`, so both pre-`addChild` `setPosition(-350, -13)` (`MainLoading.lua`)
//    and post-`addChild` `setPosition(-40, -40)` / `setPositionX(getPositionX() + 47)`
//    (`ContestReportCell.lua`, `BagArmPanel.lua`) work identically to Cocos2d-x 2.2.6.
// 2. Leaves `.pb` children created in C++ (`PbGuiLoader::CreateWidgetFromPb`) untouched in
//    `parent->_children`, preventing any double-offset.
// 3. Subclasses `ax::ui::Widget` (NOT `Layout`) so `Widget::propagateTouchEvent` /
//    `interceptTouchEvent`, `isClippingParentContainsPoint`, `Helper::seekWidgetByName/Tag`,
//    and `Widget:clone()` all work natively while Lua child/parent queries unwrap it transparently.
class WidgetChildOriginContainer final : public ax::ui::Widget {
public:
    static WidgetChildOriginContainer* create() {
        auto* ret = new WidgetChildOriginContainer();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!ax::ui::Widget::init()) return false;
        ignoreContentAdaptWithSize(false);
        _sizeType    = ax::ui::Widget::SizeType::PERCENT;
        _sizePercent = ax::Vec2(1.0f, 1.0f);
        setTouchEnabled(false);
        setMouseEnabled(false);
        setFocusEnabled(false);
        setCascadeColorEnabled(true);
        setCascadeOpacityEnabled(true);
        setAnchorPoint(ax::Vec2::ZERO);
        setContentSize(ax::Vec2::ZERO);
        setTag(ax::Node::INVALID_TAG);
        setName("");
        return true;
    }

    void setPosition(const ax::Vec2& pos) override {
        const ax::Vec2 target = _parent ? _parent->getAnchorPointInPoints() : pos;
        ax::ProtectedNode::setPosition(target);
    }

    void syncOriginWithParent() {
        if (!_parent) return;
        const ax::Vec2 targetOrigin = _parent->getAnchorPointInPoints();
        if (!getPosition().equals(targetOrigin)) {
            ax::ProtectedNode::setPosition(targetOrigin);
        }
        const ax::Vec2 parentSize = _parent->getContentSize();
        if (!getContentSize().equals(parentSize)) {
            setContentSize(parentSize);
        }
        _sizeType    = ax::ui::Widget::SizeType::PERCENT;
        _sizePercent = ax::Vec2(1.0f, 1.0f);
    }

    void onEnter() override {
        syncOriginWithParent();
        ax::ui::Widget::onEnter();
    }

    void visit(ax::Renderer* renderer, const ax::Mat4& parentTransform, uint32_t parentFlags) override {
        syncOriginWithParent();
        ax::ui::Widget::visit(renderer, parentTransform, parentFlags);
    }

    const ax::Mat4& getNodeToParentTransform() const override {
        const_cast<WidgetChildOriginContainer*>(this)->syncOriginWithParent();
        return ax::ui::Widget::getNodeToParentTransform();
    }

    void removeChild(ax::Node* child, bool cleanup = true) override {
        this->retain();
        ax::ui::Widget::removeChild(child, cleanup);
        if (_children.empty() && _parent != nullptr && !m_removingSelf) {
            m_removingSelf = true;
            _parent->removeChild(this, true);
        }
        this->release();
    }

protected:
    ax::ui::Widget* createCloneInstance() override {
        return WidgetChildOriginContainer::create();
    }

    void copySpecialProperties(ax::ui::Widget* /*model*/) override {
        ignoreContentAdaptWithSize(false);
        _sizeType    = ax::ui::Widget::SizeType::PERCENT;
        _sizePercent = ax::Vec2(1.0f, 1.0f);
        setTouchEnabled(false);
        setMouseEnabled(false);
        setFocusEnabled(false);
        setCascadeColorEnabled(true);
        setCascadeOpacityEnabled(true);
        setAnchorPoint(ax::Vec2::ZERO);
        setTag(ax::Node::INVALID_TAG);
        setName("");
    }

    void copyClonedWidgetChildren(ax::ui::Widget* model) override {
        if (!model) return;
        for (ax::Node* sub : model->getChildren()) {
            if (auto* childWidget = dynamic_cast<ax::ui::Widget*>(sub)) {
                if (ax::ui::Widget* clonedChild = childWidget->clone()) {
                    const std::string nm(childWidget->getName());
                    if (!nm.empty()) {
                        this->addChild(clonedChild, childWidget->getLocalZOrder(), nm);
                        clonedChild->setTag(childWidget->getTag());
                    } else {
                        this->addChild(clonedChild, childWidget->getLocalZOrder(), childWidget->getTag());
                    }
                }
            }
        }
    }

private:
    WidgetChildOriginContainer() = default;

    bool m_removingSelf = false;
};

inline bool isInternalOriginContainer(const ax::Node* node) noexcept {
    return dynamic_cast<const WidgetChildOriginContainer*>(node) != nullptr ||
           dynamic_cast<const WidgetAddNodeOriginContainer*>(node) != nullptr;
}

inline ax::Node* unwrapLogicalParent(ax::Node* node) noexcept {
    if (!node) return nullptr;
    ax::Node* p = node->getParent();
    while (p && isInternalOriginContainer(p)) {
        p = p->getParent();
    }
    return p;
}

void repairClonedWidgetTree(const ax::ui::Widget* src, ax::ui::Widget* dst) {
    if (!src || !dst) return;
    if (auto* dstCont = dynamic_cast<WidgetChildOriginContainer*>(dst)) {
        dstCont->syncOriginWithParent();
    } else if (auto* srcTf = dynamic_cast<const ax::ui::TextField*>(src)) {
        if (auto* dstTf = dynamic_cast<ax::ui::TextField*>(dst)) {
            dstTf->setPlaceHolder(srcTf->getPlaceHolder());
            dstTf->setPlaceHolderColor(srcTf->getPlaceHolderColor());
            dstTf->setTextColor(srcTf->getTextColor());
            dstTf->setTextHorizontalAlignment(srcTf->getTextHorizontalAlignment());
            dstTf->setTextVerticalAlignment(srcTf->getTextVerticalAlignment());
            const ax::Vec2 ts = srcTf->getTouchSize();
            if (ts.x > 0.0f && ts.y > 0.0f) {
                dstTf->setTouchAreaEnabled(true);
                dstTf->setTouchSize(ts);
            }
        }
    } else if (auto* srcImg = dynamic_cast<const ax::ui::ImageView*>(src)) {
        if (auto* dstImg = dynamic_cast<ax::ui::ImageView*>(dst)) {
            const auto rf = const_cast<ax::ui::ImageView*>(srcImg)->getRenderFile();
            if (!rf.file.empty()) {
                dstImg->loadTexture(rf.file, static_cast<ax::ui::Widget::TextureResType>(rf.type));
                if (srcImg->isScale9Enabled()) {
                    dstImg->setScale9Enabled(true);
                    dstImg->setCapInsets(srcImg->getCapInsets());
                    dstImg->setContentSize(srcImg->getContentSize());
                }
            }
        }
    } else if (auto* srcLb = dynamic_cast<const ax::ui::LoadingBar*>(src)) {
        if (auto* dstLb = dynamic_cast<ax::ui::LoadingBar*>(dst)) {
            const auto rf = const_cast<ax::ui::LoadingBar*>(srcLb)->getRenderFile();
            if (!rf.file.empty()) {
                dstLb->loadTexture(rf.file, static_cast<ax::ui::Widget::TextureResType>(rf.type));
            }
            if (srcLb->isScale9Enabled()) {
                dstLb->setScale9Enabled(true);
                dstLb->setCapInsets(srcLb->getCapInsets());
                dstLb->setContentSize(srcLb->getContentSize());
            }
            dstLb->setDirection(srcLb->getDirection());
            dstLb->setPercent(srcLb->getPercent());
        }
    } else if (auto* srcSl = dynamic_cast<const ax::ui::Slider*>(src)) {
        if (auto* dstSl = dynamic_cast<ax::ui::Slider*>(dst)) {
            const auto bf = const_cast<ax::ui::Slider*>(srcSl)->getBackFile();
            if (!bf.file.empty()) {
                dstSl->loadBarTexture(bf.file, static_cast<ax::ui::Widget::TextureResType>(bf.type));
            }
            const auto pf = const_cast<ax::ui::Slider*>(srcSl)->getProgressBarFile();
            if (!pf.file.empty()) {
                dstSl->loadProgressBarTexture(pf.file, static_cast<ax::ui::Widget::TextureResType>(pf.type));
            }
            if (srcSl->isScale9Enabled()) {
                dstSl->setScale9Enabled(true);
                dstSl->setCapInsetsBarRenderer(srcSl->getCapInsetsBarRenderer());
                dstSl->setCapInsetProgressBarRenderer(srcSl->getCapInsetsProgressBarRenderer());
                dstSl->setContentSize(srcSl->getContentSize());
            }
            dstSl->setMaxPercent(srcSl->getMaxPercent());
            dstSl->setPercent(srcSl->getPercent());
        }
    }

    std::vector<const ax::ui::Widget*> srcWidgetKids;
    std::vector<ax::ui::Widget*> dstWidgetKids;
    srcWidgetKids.reserve(src->getChildren().size());
    dstWidgetKids.reserve(dst->getChildren().size());
    for (ax::Node* scNode : src->getChildren()) {
        if (auto* sc = dynamic_cast<const ax::ui::Widget*>(scNode)) srcWidgetKids.push_back(sc);
    }
    for (ax::Node* dcNode : dst->getChildren()) {
        if (auto* dc = dynamic_cast<ax::ui::Widget*>(dcNode)) dstWidgetKids.push_back(dc);
    }
    const size_t n = std::min(srcWidgetKids.size(), dstWidgetKids.size());
    for (size_t i = 0; i < n; ++i) {
        repairClonedWidgetTree(srcWidgetKids[i], dstWidgetKids[i]);
    }
}

int hook_Widget_clone(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "LuaHelpers",
            "Widget:clone() called on null/expired userdata — returning nil");
        lua_pushnil(L);
        return 1;
    }
    ax::ui::Widget* cloned = self->clone();
    if (cloned) {
        repairClonedWidgetTree(self, cloned);
        gclient::assets::PbGuiLoader::RebindClonedGuiAnimations(self, cloned);
    }
    pushAxObj(L, cloned);
    return 1;
}

// --- CCArray-Compatible Lua Table Helper for getChildren() / getNodes() ---
bool luaValuesMatchOrSameAxPtr(lua_State* L, int idx1, int idx2) {
    if (lua_rawequal(L, idx1, idx2)) return true;
    if (lua_type(L, idx1) == LUA_TUSERDATA && lua_type(L, idx2) == LUA_TUSERDATA) {
        void* p1 = tolua_tousertype(L, idx1, nullptr);
        void* p2 = tolua_tousertype(L, idx2, nullptr);
        return p1 != nullptr && p1 == p2;
    }
    return false;
}

int luaCompatArr_count(lua_State* L) {
    lua_pushinteger(L, lua_istable(L, 1) ? static_cast<lua_Integer>(lua_objlen(L, 1)) : 0);
    return 1;
}

int luaCompatArr_objectAtIndex(lua_State* L) {
    if (!lua_istable(L, 1)) {
        lua_pushnil(L);
        return 1;
    }
    const lua_Integer zeroIdx = lua_isnumber(L, 2) ? lua_tointeger(L, 2) : 0;
    if (zeroIdx < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, 1, static_cast<int>(zeroIdx + 1));
    return 1;
}

int luaCompatArr_lastObject(lua_State* L) {
    if (!lua_istable(L, 1)) {
        lua_pushnil(L);
        return 1;
    }
    const size_t len = lua_objlen(L, 1);
    if (len == 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, 1, static_cast<int>(len));
    return 1;
}

int luaCompatArr_randomObject(lua_State* L) {
    if (!lua_istable(L, 1)) {
        lua_pushnil(L);
        return 1;
    }
    const size_t len = lua_objlen(L, 1);
    if (len == 0) {
        lua_pushnil(L);
        return 1;
    }
    const int pick = static_cast<int>((static_cast<size_t>(std::rand()) % len) + 1u);
    lua_rawgeti(L, 1, pick);
    return 1;
}

int luaCompatArr_containsObject(lua_State* L) {
    if (!lua_istable(L, 1) || lua_isnoneornil(L, 2)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const size_t len = lua_objlen(L, 1);
    for (size_t i = 1; i <= len; ++i) {
        lua_rawgeti(L, 1, static_cast<int>(i));
        const bool match = luaValuesMatchOrSameAxPtr(L, -1, 2);
        lua_pop(L, 1);
        if (match) {
            lua_pushboolean(L, 1);
            return 1;
        }
    }
    lua_pushboolean(L, 0);
    return 1;
}

int luaCompatArr_indexOfObject(lua_State* L) {
    if (!lua_istable(L, 1) || lua_isnoneornil(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    const size_t len = lua_objlen(L, 1);
    for (size_t i = 1; i <= len; ++i) {
        lua_rawgeti(L, 1, static_cast<int>(i));
        const bool match = luaValuesMatchOrSameAxPtr(L, -1, 2);
        lua_pop(L, 1);
        if (match) {
            lua_pushinteger(L, static_cast<lua_Integer>(i - 1));
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int luaCompatArr_addObject(lua_State* L) {
    if (lua_istable(L, 1) && !lua_isnoneornil(L, 2)) {
        const size_t len = lua_objlen(L, 1);
        lua_pushvalue(L, 2);
        lua_rawseti(L, 1, static_cast<int>(len + 1));
    }
    return 0;
}

int luaCompatArr_removeLastObject(lua_State* L) {
    if (lua_istable(L, 1)) {
        const size_t len = lua_objlen(L, 1);
        if (len > 0) {
            lua_pushnil(L);
            lua_rawseti(L, 1, static_cast<int>(len));
        }
    }
    return 0;
}

int luaCompatArr_removeAllObjects(lua_State* L) {
    if (lua_istable(L, 1)) {
        for (size_t len = lua_objlen(L, 1); len > 0; --len) {
            lua_pushnil(L);
            lua_rawseti(L, 1, static_cast<int>(len));
        }
    }
    return 0;
}

int luaCompatArr_removeObjectAtIndex(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    const lua_Integer zeroIdx = lua_isnumber(L, 2) ? lua_tointeger(L, 2) : -1;
    const size_t len = lua_objlen(L, 1);
    if (zeroIdx < 0 || static_cast<size_t>(zeroIdx) >= len) return 0;
    for (size_t i = static_cast<size_t>(zeroIdx) + 1u; i < len; ++i) {
        lua_rawgeti(L, 1, static_cast<int>(i + 1u));
        lua_rawseti(L, 1, static_cast<int>(i));
    }
    lua_pushnil(L);
    lua_rawseti(L, 1, static_cast<int>(len));
    return 0;
}

void pushNodeListAsCompatArray(lua_State* L, const std::vector<ax::Node*>& items) {
    lua_createtable(L, static_cast<int>(items.size()), 0);
    int outIdx = 1;
    for (ax::Node* n : items) {
        if (!n) continue;
        pushAxObj(L, n);
        lua_rawseti(L, -2, outIdx++);
    }

    static constexpr const char* kCompatArrMtKey = "__gclient_ccarray_table_mt__";
    lua_getfield(L, LUA_REGISTRYINDEX, kCompatArrMtKey);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_createtable(L, 0, 2);
        lua_createtable(L, 0, 11);
        static constexpr luaL_Reg kArrMethods[] = {
            {"count",                   luaCompatArr_count},
            {"objectAtIndex",           luaCompatArr_objectAtIndex},
            {"lastObject",              luaCompatArr_lastObject},
            {"randomObject",            luaCompatArr_randomObject},
            {"containsObject",          luaCompatArr_containsObject},
            {"indexOfObject",           luaCompatArr_indexOfObject},
            {"addObject",               luaCompatArr_addObject},
            {"removeLastObject",        luaCompatArr_removeLastObject},
            {"removeAllObjects",        luaCompatArr_removeAllObjects},
            {"removeObjectAtIndex",     luaCompatArr_removeObjectAtIndex},
            {"fastRemoveObjectAtIndex", luaCompatArr_removeObjectAtIndex},
        };
        lb::registerMethodTable(L, -1, kArrMethods);
        lua_setfield(L, -2, "__index");
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, kCompatArrMtKey);
    }
    lua_setmetatable(L, -2);
}

// --- Widget:addNode / getNodes / removeNode Family ---
WidgetAddNodeOriginContainer* getOrCreateAddNodeContainer(ax::ui::Widget* self, int zOrder) {
    if (!self) return nullptr;
    for (ax::Node* prot : self->getProtectedChildren()) {
        if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
            if (cont->getLocalZOrder() == zOrder) {
                cont->syncOriginWithParent();
                return cont;
            }
        }
    }
    const bool trackAnchor = (dynamic_cast<ax::ui::Layout*>(self) == nullptr);
    auto* cont = WidgetAddNodeOriginContainer::create(trackAnchor);
    if (!cont) return nullptr;
    self->addProtectedChild(cont, zOrder, -1);
    cont->syncOriginWithParent();
    return cont;
}

int hook_Widget_addNode(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self || !child || child == self) return 0;
    const int z = (lua_gettop(L) >= 3 && lua_type(L, 3) == LUA_TNUMBER)
        ? static_cast<int>(lua_tointeger(L, 3))
        : child->getLocalZOrder();
    const bool hasTagArg = (lua_gettop(L) >= 4 && lua_type(L, 4) == LUA_TNUMBER);
    const int tag = hasTagArg ? static_cast<int>(lua_tointeger(L, 4)) : child->getTag();
    const std::string savedName(child->getName());

    if (auto* cont = getOrCreateAddNodeContainer(self, z)) {
        if (child->getParent() == cont) {
            cont->reorderChild(child, z);
            if (hasTagArg) child->setTag(tag);
        } else if (child->getParent() != nullptr) {
            child->retain();
            child->removeFromParentAndCleanup(false);
            cont->addChild(child, z, tag);
            if (!savedName.empty()) child->setName(savedName);
            child->release();
        } else {
            cont->addChild(child, z, tag);
            if (!savedName.empty()) child->setName(savedName);
        }
    } else {
        self->addProtectedChild(child, z, tag);
    }
    return 0;
}

int hook_Widget_removeNode(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self || !child) return 0;
    const bool cleanup = (lua_gettop(L) >= 3 && lua_isboolean(L, 3)) ? (lua_toboolean(L, 3) != 0) : true;
    const std::vector<ax::Node*> protSnap(self->getProtectedChildren().begin(),
                                          self->getProtectedChildren().end());
    for (ax::Node* prot : protSnap) {
        if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
            if (child->getParent() == cont) {
                cont->removeChild(child, cleanup);
                return 0;
            }
        }
    }
    self->removeProtectedChild(child, cleanup);
    return 0;
}

int hook_Widget_removeNodeByTag(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self || lua_type(L, 2) != LUA_TNUMBER) return 0;
    const int tag = static_cast<int>(lua_tointeger(L, 2));
    if (tag == ax::Node::INVALID_TAG) return 0;
    const bool cleanup = (lua_gettop(L) >= 3 && lua_isboolean(L, 3)) ? (lua_toboolean(L, 3) != 0) : true;
    const std::vector<ax::Node*> protSnap(self->getProtectedChildren().begin(),
                                          self->getProtectedChildren().end());
    for (ax::Node* prot : protSnap) {
        if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
            if (ax::Node* found = cont->getChildByTag(tag)) {
                cont->removeChild(found, cleanup);
                return 0;
            }
        }
    }
    return 0;
}

int hook_Widget_removeAllNodes(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self) return 0;
    std::vector<WidgetAddNodeOriginContainer*> containers;
    for (ax::Node* prot : self->getProtectedChildren()) {
        if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
            cont->retain();
            containers.push_back(cont);
        }
    }
    for (auto* cont : containers) {
        cont->removeAllChildrenWithCleanup(true);
        if (cont->getParent() == self) {
            self->removeProtectedChild(cont, true);
        }
        cont->release();
    }
    return 0;
}

ax::Node* findLiveNodeByTagInWidget(ax::ui::Widget* self, int tag) {
    if (!self || tag == ax::Node::INVALID_TAG) return nullptr;
    self->sortAllProtectedChildren();
    for (ax::Node* prot : self->getProtectedChildren()) {
        if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
            cont->sortAllChildren();
            for (ax::Node* ch : cont->getChildren()) {
                if (ch && ch->getParent() == cont && ch->getTag() == tag) {
                    return ch;
                }
            }
        }
    }
    return nullptr;
}

int hook_Widget_getNodeByTag(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self || lua_type(L, 2) != LUA_TNUMBER) {
        lua_pushnil(L);
        return 1;
    }
    const int tag = static_cast<int>(lua_tointeger(L, 2));
    pushAxObj(L, findLiveNodeByTagInWidget(self, tag));
    return 1;
}

int hook_Widget_getNodes(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    std::vector<ax::Node*> liveNodes;
    if (self) {
        self->sortAllProtectedChildren();
        for (ax::Node* prot : self->getProtectedChildren()) {
            if (auto* cont = dynamic_cast<WidgetAddNodeOriginContainer*>(prot)) {
                cont->sortAllChildren();
                for (ax::Node* ch : cont->getChildren()) {
                    if (ch && ch->getParent() == cont) {
                        liveNodes.push_back(ch);
                    }
                }
            }
        }
    }
    pushNodeListAsCompatArray(L, liveNodes);
    return 1;
}

// --- Issue #24: Widget:addChild / getChildren / removeChild / Parent / Helper Family ---
void attachChildPreservingIdentity(
    ax::Node* targetParent,
    ax::Node* child,
    int zOrder,
    bool hasTagArg,
    int tagArg,
    bool hasNameArg,
    const char* nameArg)
{
    if (!targetParent || !child) return;
    const int finalTag = hasTagArg ? tagArg : child->getTag();
    const std::string finalName = hasNameArg
        ? std::string(nameArg ? nameArg : "")
        : std::string(child->getName());

    auto doAdd = [&]() {
        if (hasNameArg || (!hasTagArg && !finalName.empty())) {
            targetParent->addChild(child, zOrder, finalName);
            if (finalTag != ax::Node::INVALID_TAG) {
                child->setTag(finalTag);
            }
        } else {
            targetParent->addChild(child, zOrder, finalTag);
            if (!finalName.empty()) {
                child->setName(finalName);
            }
        }
    };

    ax::Node* effectiveContainer = targetParent;
    if (auto* sv = dynamic_cast<ax::ui::ScrollView*>(targetParent)) {
        if (sv->getInnerContainer()) {
            effectiveContainer = sv->getInnerContainer();
        }
    }
    if (child->getParent() == effectiveContainer) {
        effectiveContainer->reorderChild(child, zOrder);
        if (hasTagArg) child->setTag(finalTag);
        if (hasNameArg) child->setName(finalName);
        return;
    }

    if (child->getParent() != nullptr) {
        child->retain();
        child->removeFromParentAndCleanup(false);
        doAdd();
        child->release();
    } else {
        doAdd();
    }
}

int hook_Widget_addChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self || !child || child == self) return 0;

    const int top = lua_gettop(L);
    const int z = (top >= 3 && lua_type(L, 3) == LUA_TNUMBER)
        ? static_cast<int>(lua_tointeger(L, 3))
        : child->getLocalZOrder();
    const bool hasTagArg  = (top >= 4 && lua_type(L, 4) == LUA_TNUMBER);
    const int tagArg      = hasTagArg ? static_cast<int>(lua_tointeger(L, 4)) : child->getTag();
    const bool hasNameArg = (top >= 4 && lua_type(L, 4) == LUA_TSTRING);
    const char* nameArg   = hasNameArg ? lua_tostring(L, 4) : nullptr;

    // 1. Layout subclasses (`Layout`, `ScrollView`, `ListView`, `PageView`, `HBox`, `VBox`,
    //    `RelativeBox`) use bottom-left `(0, 0)` child origin in both 2.2.6 and Axmol.
    if (dynamic_cast<ax::ui::Layout*>(self) != nullptr) {
        attachChildPreservingIdentity(self, child, z, hasTagArg, tagArg, hasNameArg, nameArg);
        return 0;
    }

    // 2. `.pb` children already attached directly to `self` in C++ (`PbGuiLoader::CreateWidgetFromPb`)
    //    already have `+ parentAnchorOffset` baked in — NEVER wrap or double-offset them.
    if (child->getParent() == self) {
        self->reorderChild(child, z);
        if (hasTagArg) child->setTag(tagArg);
        if (hasNameArg && nameArg) child->setName(nameArg);
        return 0;
    }

    // 3. Re-adding a Lua child already inside one of `self`'s `WidgetChildOriginContainer`s:
    if (auto* existingCont = dynamic_cast<WidgetChildOriginContainer*>(child->getParent());
        existingCont && existingCont->getParent() == self) {
        self->reorderChild(existingCont, z);
        child->setLocalZOrder(z);
        if (hasTagArg) child->setTag(tagArg);
        if (hasNameArg && nameArg) child->setName(nameArg);
        existingCont->syncOriginWithParent();
        return 0;
    }

    // 4. Non-`Layout` `Widget` (`ImageView`, `Button`, `LoadingBar`, `CheckBox`, `Slider`,
    //    `Text`, `TextAtlas`, `TextBMFont`, `TextField`, etc.): attach inside an anchor-origin
    //    container positioned at `self->getAnchorPointInPoints()`.
    if (auto* cont = WidgetChildOriginContainer::create()) {
        self->addChild(cont, z);
        cont->syncOriginWithParent();
        attachChildPreservingIdentity(cont, child, z, hasTagArg, tagArg, hasNameArg, nameArg);
    } else {
        attachChildPreservingIdentity(self, child, z, hasTagArg, tagArg, hasNameArg, nameArg);
    }
    return 0;
}

int hook_Widget_removeChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self || !child) return 0;
    const bool cleanup = (lua_gettop(L) >= 3 && lua_isboolean(L, 3))
        ? (lua_toboolean(L, 3) != 0)
        : true;

    if (child->getParent() == self) {
        self->removeChild(child, cleanup);
        return 0;
    }
    if (auto* sv = dynamic_cast<ax::ui::ScrollView*>(self)) {
        if (sv->getInnerContainer() && child->getParent() == sv->getInnerContainer()) {
            self->removeChild(child, cleanup);
            return 0;
        }
    }
    if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(child->getParent());
        cont && cont->getParent() == self) {
        cont->removeChild(child, cleanup);
        return 0;
    }
    if (auto* nCont = dynamic_cast<WidgetAddNodeOriginContainer*>(child->getParent());
        nCont && nCont->getParent() == self) {
        nCont->removeChild(child, cleanup);
        return 0;
    }
    return 0;
}

inline void sortWidgetLogicalChildren(ax::ui::Widget* self) {
    if (!self) return;
    self->sortAllChildren();
    if (auto* sv = dynamic_cast<ax::ui::ScrollView*>(self)) {
        if (sv->getInnerContainer()) {
            sv->getInnerContainer()->sortAllChildren();
        }
    }
}

int hook_Widget_removeChildByTag(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self || lua_type(L, 2) != LUA_TNUMBER) return 0;
    const int tag = static_cast<int>(lua_tointeger(L, 2));
    if (tag == ax::Node::INVALID_TAG) return 0;
    const bool cleanup = (lua_gettop(L) >= 3 && lua_isboolean(L, 3))
        ? (lua_toboolean(L, 3) != 0)
        : true;

    sortWidgetLogicalChildren(self);
    const std::vector<ax::Node*> kidsSnap(self->getChildren().begin(), self->getChildren().end());
    for (ax::Node* ch : kidsSnap) {
        if (!ch) continue;
        if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
            if (ax::Node* found = cont->getChildByTag(tag)) {
                cont->removeChild(found, cleanup);
                return 0;
            }
        } else if (!isInternalOriginContainer(ch) && ch->getTag() == tag) {
            self->removeChild(ch, cleanup);
            return 0;
        }
    }
    return 0;
}

int hook_Widget_removeChildByName(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    const char* name = lua_tostring(L, 2);
    if (!self || !name || !*name) return 0;
    const bool cleanup = (lua_gettop(L) >= 3 && lua_isboolean(L, 3))
        ? (lua_toboolean(L, 3) != 0)
        : true;

    sortWidgetLogicalChildren(self);
    const std::vector<ax::Node*> kidsSnap(self->getChildren().begin(), self->getChildren().end());
    for (ax::Node* ch : kidsSnap) {
        if (!ch) continue;
        if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
            if (ax::Node* found = cont->getChildByName(name)) {
                cont->removeChild(found, cleanup);
                return 0;
            }
        } else if (!isInternalOriginContainer(ch) && ch->getName() == name) {
            self->removeChild(ch, cleanup);
            return 0;
        }
    }
    return 0;
}

int hook_Widget_removeAllChildren(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self) return 0;
    const bool cleanup = (lua_gettop(L) >= 2 && lua_isboolean(L, 2))
        ? (lua_toboolean(L, 2) != 0)
        : true;

    std::vector<WidgetChildOriginContainer*> containers;
    for (ax::Node* ch : self->getChildren()) {
        if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
            cont->retain();
            containers.push_back(cont);
        }
    }
    for (auto* cont : containers) {
        cont->removeAllChildrenWithCleanup(cleanup);
        cont->release();
    }
    self->removeAllChildrenWithCleanup(cleanup);
    return 0;
}

int hook_Widget_getChildByName(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    const char* name = lua_tostring(L, 2);
    if (!self || !name || !*name) {
        lua_pushnil(L);
        return 1;
    }
    sortWidgetLogicalChildren(self);
    for (ax::Node* ch : self->getChildren()) {
        if (!ch) continue;
        if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
            if (ax::Node* found = cont->getChildByName(name)) {
                pushAxObj(L, found);
                return 1;
            }
        } else if (!isInternalOriginContainer(ch) && ch->getName() == name) {
            pushAxObj(L, ch);
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int hook_Widget_getChildByTag(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    if (!self || lua_type(L, 2) != LUA_TNUMBER) {
        lua_pushnil(L);
        return 1;
    }
    const int tag = static_cast<int>(lua_tointeger(L, 2));
    if (tag == ax::Node::INVALID_TAG) {
        lua_pushnil(L);
        return 1;
    }
    sortWidgetLogicalChildren(self);
    for (ax::Node* ch : self->getChildren()) {
        if (!ch) continue;
        if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
            if (ax::Node* found = cont->getChildByTag(tag)) {
                pushAxObj(L, found);
                return 1;
            }
        } else if (!isInternalOriginContainer(ch) && ch->getTag() == tag) {
            pushAxObj(L, ch);
            return 1;
        }
    }
    // Match 2.2.6 fallback: check live `addNode` children by tag if not in `_children`.
    pushAxObj(L, findLiveNodeByTagInWidget(self, tag));
    return 1;
}

int hook_Widget_getChildren(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    std::vector<ax::Node*> flatKids;
    if (self) {
        sortWidgetLogicalChildren(self);
        flatKids.reserve(self->getChildren().size());
        for (ax::Node* ch : self->getChildren()) {
            if (!ch) continue;
            if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
                cont->sortAllChildren();
                for (ax::Node* inner : cont->getChildren()) {
                    if (inner && inner->getParent() == cont) {
                        flatKids.push_back(inner);
                    }
                }
            } else if (!isInternalOriginContainer(ch)) {
                flatKids.push_back(ch);
            }
        }
    }
    pushNodeListAsCompatArray(L, flatKids);
    return 1;
}

int hook_Widget_getChildrenCount(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    lua_Integer total = 0;
    if (self) {
        for (ax::Node* ch : self->getChildren()) {
            if (!ch) continue;
            if (auto* cont = dynamic_cast<WidgetChildOriginContainer*>(ch)) {
                for (ax::Node* inner : cont->getChildren()) {
                    if (inner && inner->getParent() == cont) ++total;
                }
            } else if (!isInternalOriginContainer(ch)) {
                ++total;
            }
        }
    }
    lua_pushinteger(L, total);
    return 1;
}

int hook_Node_getParent(lua_State* L) {
    auto* self = lb::getAxObject<ax::Node>(L, 1);
    pushAxObj(L, unwrapLogicalParent(self));
    return 1;
}

int hook_Widget_getWidgetParent(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Widget>(L, 1);
    pushAxObj(L, dynamic_cast<ax::ui::Widget*>(unwrapLogicalParent(self)));
    return 1;
}

int hook_Node_setLocalZOrder(lua_State* L) {
    auto* self = lb::getAxObject<ax::Node>(L, 1);
    if (!self || lua_type(L, 2) != LUA_TNUMBER) return 0;
    const int z = static_cast<int>(lua_tointeger(L, 2));
    self->setLocalZOrder(z);
    if (auto* cCont = dynamic_cast<WidgetChildOriginContainer*>(self->getParent())) {
        if (cCont->getChildrenCount() <= 1) {
            if (ax::Node* realParent = cCont->getParent()) {
                realParent->reorderChild(cCont, z);
            } else {
                cCont->setLocalZOrder(z);
            }
        }
    } else if (auto* nCont = dynamic_cast<WidgetAddNodeOriginContainer*>(self->getParent())) {
        if (nCont->getChildrenCount() <= 1) {
            nCont->setLocalZOrder(z);
        } else if (auto* wParent = dynamic_cast<ax::ui::Widget*>(nCont->getParent())) {
            if (auto* dstCont = getOrCreateAddNodeContainer(wParent, z); dstCont && dstCont != nCont) {
                const int savedTag = self->getTag();
                const std::string savedName(self->getName());
                self->retain();
                self->removeFromParentAndCleanup(false);
                dstCont->addChild(self, z, savedTag);
                if (!savedName.empty()) self->setName(savedName);
                self->release();
            }
        }
    }
    return 0;
}

int hook_Node_reorderChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::Node>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self || !child || lua_type(L, 3) != LUA_TNUMBER) return 0;
    const int z = static_cast<int>(lua_tointeger(L, 3));

    if (child->getParent() == self) {
        self->reorderChild(child, z);
        return 0;
    }
    if (auto* sv = dynamic_cast<ax::ui::ScrollView*>(self)) {
        if (sv->getInnerContainer() && child->getParent() == sv->getInnerContainer()) {
            sv->getInnerContainer()->reorderChild(child, z);
            return 0;
        }
    }
    if (auto* cCont = dynamic_cast<WidgetChildOriginContainer*>(child->getParent());
        cCont && cCont->getParent() == self) {
        self->reorderChild(cCont, z);
        child->setLocalZOrder(z);
        return 0;
    }
    if (auto* nCont = dynamic_cast<WidgetAddNodeOriginContainer*>(child->getParent());
        nCont && nCont->getParent() == self) {
        child->setLocalZOrder(z);
        if (nCont->getChildrenCount() <= 1) {
            nCont->setLocalZOrder(z);
        } else if (auto* wSelf = dynamic_cast<ax::ui::Widget*>(self)) {
            if (auto* dstCont = getOrCreateAddNodeContainer(wSelf, z); dstCont && dstCont != nCont) {
                const int savedTag = child->getTag();
                const std::string savedName(child->getName());
                child->retain();
                child->removeFromParentAndCleanup(false);
                dstCont->addChild(child, z, savedTag);
                if (!savedName.empty()) child->setName(savedName);
                child->release();
            }
        }
    }
    return 0;
}

int hook_Node_removeFromParentAndCleanup(lua_State* L) {
    auto* self = lb::getAxObject<ax::Node>(L, 1);
    if (!self) return 0;
    const bool cleanup = (lua_gettop(L) >= 2 && lua_isboolean(L, 2))
        ? (lua_toboolean(L, 2) != 0)
        : true;
    self->removeFromParentAndCleanup(cleanup);
    return 0;
}

int hook_Helper_seekWidgetByName(lua_State* L) {
    const int base = lb::firstArgIndex(L);
    auto* root = lb::getAxObject<ax::ui::Widget>(L, base);
    const char* name = lua_tostring(L, base + 1);
    if (!root || !name || !*name) {
        lua_pushnil(L);
        return 1;
    }
    ax::ui::Widget* found = ax::ui::Helper::seekWidgetByName(root, name);
    if (found && isInternalOriginContainer(found)) found = nullptr;
    pushAxObj(L, found);
    return 1;
}

int hook_Helper_seekWidgetByTag(lua_State* L) {
    const int base = lb::firstArgIndex(L);
    auto* root = lb::getAxObject<ax::ui::Widget>(L, base);
    if (!root || lua_type(L, base + 1) != LUA_TNUMBER) {
        lua_pushnil(L);
        return 1;
    }
    const int tag = static_cast<int>(lua_tointeger(L, base + 1));
    if (tag == ax::Node::INVALID_TAG) {
        lua_pushnil(L);
        return 1;
    }
    ax::ui::Widget* found = ax::ui::Helper::seekWidgetByTag(root, tag);
    if (found && isInternalOriginContainer(found)) found = nullptr;
    pushAxObj(L, found);
    return 1;
}

template <typename WidgetT, typename CallFn>
int hookWidgetLoadTexImpl(lua_State* L, CallFn&& call) {
    auto* self = lb::getAxObject<WidgetT>(L, 1);
    const char* raw = lua_tostring(L, 2);
    if (!self || !raw || !*raw) return 0;
    std::string path;
    const auto rt = resolveWidgetTexArg(raw, static_cast<int>(lua_tointeger(L, 3)), lua_isnumber(L, 3) != 0, path);
    if (!path.empty()) call(self, path, rt);
    return 0;
}

int hook_ImageView_loadTexture(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::ImageView>(L, [](auto* s, const std::string& p, auto rt) {
        bool fx = false;
        bool fy = false;
        if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(s->getVirtualRenderer())) {
            fx = r->isFlippedX();
            fy = r->isFlippedY();
        }
        s->loadTexture(p, rt);
        if (fx || fy) {
            if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(s->getVirtualRenderer())) {
                if (fx) r->setFlippedX(true);
                if (fy) r->setFlippedY(true);
            }
        }
    });
}

int hook_ImageView_setFlippedX(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::ImageView>(L, 1)) {
        const bool flipped = lua_toboolean(L, 2) != 0;
        self->setFlippedX(false);
        if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(self->getVirtualRenderer())) {
            r->setFlippedX(flipped);
        } else if (auto* sp = dynamic_cast<ax::Sprite*>(self->getVirtualRenderer())) {
            sp->setFlippedX(flipped);
        }
    }
    return 0;
}

int hook_ImageView_setFlippedY(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::ImageView>(L, 1)) {
        const bool flipped = lua_toboolean(L, 2) != 0;
        self->setFlippedY(false);
        if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(self->getVirtualRenderer())) {
            r->setFlippedY(flipped);
        } else if (auto* sp = dynamic_cast<ax::Sprite*>(self->getVirtualRenderer())) {
            sp->setFlippedY(flipped);
        }
    }
    return 0;
}

int hook_ImageView_isFlippedX(lua_State* L) {
    bool flipped = false;
    if (auto* self = lb::getAxObject<ax::ui::ImageView>(L, 1)) {
        if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(self->getVirtualRenderer())) {
            flipped = r->isFlippedX();
        } else {
            flipped = self->isFlippedX();
        }
    }
    lua_pushboolean(L, flipped ? 1 : 0);
    return 1;
}

int hook_ImageView_isFlippedY(lua_State* L) {
    bool flipped = false;
    if (auto* self = lb::getAxObject<ax::ui::ImageView>(L, 1)) {
        if (auto* r = dynamic_cast<ax::ui::Scale9Sprite*>(self->getVirtualRenderer())) {
            flipped = r->isFlippedY();
        } else {
            flipped = self->isFlippedY();
        }
    }
    lua_pushboolean(L, flipped ? 1 : 0);
    return 1;
}

int hook_ImageView_setTextureRect(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::ImageView>(L, 1);
    ax::Rect rect;
    if (!self || !readLuaRect(L, 2, rect)) return 0;
    if (rect.size.width <= 0.0f || rect.size.height <= 0.0f) return 0;
    if (self->isScale9Enabled()) self->setScale9Enabled(false);
    auto* s9 = dynamic_cast<ax::ui::Scale9Sprite*>(self->getVirtualRenderer());
    auto* sp = s9 ? s9->getSprite() : dynamic_cast<ax::Sprite*>(self->getVirtualRenderer());
    if (sp && sp->getTexture()) {
        if (auto* sf = ax::SpriteFrame::createWithTexture(sp->getTexture(), rect)) {
            struct ImageViewTexAccess : public ax::ui::ImageView {
                static void applyCroppedFrame(ax::ui::ImageView* iv, ax::SpriteFrame* frame) {
                    auto* acc = static_cast<ImageViewTexAccess*>(iv);
                    acc->_imageRenderer->initWithSpriteFrame(frame);
                    acc->setupTexture();
                }
            };
            ImageViewTexAccess::applyCroppedFrame(self, sf);
        }
    }
    return 0;
}

int hook_BatchNode_create(lua_State* L) {
    pushAxObj(L, ax::Node::create(), "ax.Node");
    return 1;
}

int hook_SpriteBatchNode_create(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    const std::string rawPath = lb::optString(L, arg, "");
    const ssize_t capacity = (std::max<ssize_t>)(1, static_cast<ssize_t>(lb::optInt(L, arg + 1, 29)));
    ax::Texture2D* tex = nullptr;
    auto* dir = ax::Director::getInstance();
    auto* tc = dir ? dir->getTextureCache() : nullptr;
    auto* fu = ax::FileUtils::getInstance();
    if (!rawPath.empty() && tc && fu) {
        for (const auto& cand : gclient::assets::PlistbLoader::BuildTextureCandidatePaths(rawPath)) {
            const std::string resolved = gclient::compat::ResolveConvertedAssetPath(cand);
            if (fu->isFileExist(resolved)) {
                tex = tc->addImage(resolved);
                if (tex) break;
            }
        }
    }
    if (!tex && tc) tex = tc->getWhiteTexture();
    auto* node = tex
        ? ax::GClientSpriteBatchNode::createWithTexture(tex, capacity)
        : ax::GClientSpriteBatchNode::create();
    pushAxObj(L, node, "ax.SpriteBatchNode");
    return 1;
}

int hook_SpriteBatchNode_createWithTexture(lua_State* L) {
    const int arg = lb::firstArgIndex(L);
    auto* tex = lb::getAxObject<ax::Texture2D>(L, arg);
    const ssize_t capacity = (std::max<ssize_t>)(1, static_cast<ssize_t>(lb::optInt(L, arg + 1, 29)));
    if (!tex) {
        if (auto* dir = ax::Director::getInstance()) {
            if (auto* tc = dir->getTextureCache()) tex = tc->getWhiteTexture();
        }
    }
    auto* node = tex
        ? ax::GClientSpriteBatchNode::createWithTexture(tex, capacity)
        : ax::GClientSpriteBatchNode::create();
    pushAxObj(L, node, "ax.SpriteBatchNode");
    return 1;
}

int hook_SpriteBatchNode_new(lua_State* L) {
    auto* node = new ax::GClientSpriteBatchNode();
    node->autorelease();
    pushAxObj(L, node, "ax.SpriteBatchNode");
    return 1;
}

int hook_SpriteBatchNode_initWithTexture(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) {
        lua_pushboolean(L, 0);
        return 1;
    }
    auto* tex = lb::getAxObject<ax::Texture2D>(L, 2);
    const ssize_t capacity = (std::max<ssize_t>)(1, static_cast<ssize_t>(lb::optInt(L, 3, 29)));
    bool ok = false;
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        ok = compatBatch->initWithTexture(tex, capacity);
    } else if (tex) {
        ok = self->initWithTexture(tex, capacity);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

int hook_SpriteBatchNode_initWithFile(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const std::string rawPath = lb::optString(L, 2, "");
    const ssize_t capacity = (std::max<ssize_t>)(1, static_cast<ssize_t>(lb::optInt(L, 3, 29)));
    bool ok = false;
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        ok = compatBatch->initWithFile(rawPath, capacity);
    } else if (!rawPath.empty()) {
        ok = self->initWithFile(gclient::compat::ResolveConvertedAssetPath(rawPath), capacity);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

int hook_SpriteBatchNode_addChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!child || child == self) {
        lua_settop(L, 1);
        return 1;
    }

    const int top = lua_gettop(L);
    const int zOrder = (top >= 3 && lua_type(L, 3) == LUA_TNUMBER)
        ? static_cast<int>(lua_tointeger(L, 3))
        : child->getLocalZOrder();
    const bool hasTagArg  = (top >= 4 && lua_type(L, 4) == LUA_TNUMBER);
    const bool hasNameArg = (top >= 4 && lua_type(L, 4) == LUA_TSTRING);
    const int tagArg      = hasTagArg ? static_cast<int>(lua_tointeger(L, 4)) : child->getTag();
    const char* nameArg   = hasNameArg ? lua_tostring(L, 4) : nullptr;

    if (child->getParent() == self) {
        self->reorderChild(child, zOrder);
        if (hasTagArg) child->setTag(tagArg);
        else if (hasNameArg && nameArg) child->setName(nameArg);
        lua_settop(L, 1);
        return 1;
    }

    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        const bool needReparent = (child->getParent() != nullptr);
        if (needReparent) {
            child->retain();
            child->removeFromParentAndCleanup(false);
        }
        if (hasNameArg && nameArg) {
            compatBatch->addChild(child, zOrder, std::string_view(nameArg));
        } else {
            compatBatch->addChild(child, zOrder, tagArg);
        }
        if (needReparent) {
            child->release();
        }
        lua_settop(L, 1);
        return 1;
    }

    auto* sp = dynamic_cast<ax::Sprite*>(child);
    auto* batchTex = self->getTexture();
    if (sp && sp->getTexture() && batchTex &&
        sp->getTexture()->getBackendTexture() != nullptr &&
        sp->getTexture()->getBackendTexture() == batchTex->getBackendTexture()) {
        const bool needReparent = (sp->getParent() != nullptr);
        if (needReparent) {
            sp->retain();
            sp->removeFromParentAndCleanup(false);
        }
        if (hasNameArg && nameArg) {
            self->addChild(sp, zOrder, std::string_view(nameArg));
        } else {
            self->addChild(sp, zOrder, tagArg);
        }
        if (needReparent) {
            sp->release();
        }
    } else {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "SpriteBatchNode",
            "Skipping incompatible addChild on non-compat ax::SpriteBatchNode");
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_removeChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!child || child->getParent() != self) {
        lua_settop(L, 1);
        return 1;
    }
    const bool cleanup = (lua_gettop(L) >= 3) ? lb::optBool(L, 3, true) : true;
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        compatBatch->removeChild(child, cleanup);
    } else {
        auto* sp = dynamic_cast<ax::Sprite*>(child);
        if (sp && sp->getBatchNode() == self) {
            self->removeChild(sp, cleanup);
        }
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_removeAllChildrenWithCleanup(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    const bool cleanup = (lua_gettop(L) >= 2) ? lb::optBool(L, 2, true) : true;
    self->removeAllChildrenWithCleanup(cleanup);
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_reorderChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (!self) return 0;
    if (child && child->getParent() == self && lua_isnumber(L, 3)) {
        self->reorderChild(child, static_cast<int>(lua_tointeger(L, 3)));
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_getTextureAtlas(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    // GClientSpriteBatchNode delegates rendering directly to ax::Node without atlas quads,
    // and ax.TextureAtlas is unregistered in tolua++; returning nil avoids corrupting _luaID.
    lua_pushnil(L);
    return 1;
}

int hook_SpriteBatchNode_setTextureAtlas(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    if (!dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "SpriteBatchNode",
            "Ignoring setTextureAtlas on non-compat ax::SpriteBatchNode");
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_reserveCapacity(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    const ssize_t capacity = (std::max<ssize_t>)(
        1, static_cast<ssize_t>(lb::optInt(L, 2, ax::GClientSpriteBatchNode::kDefaultCapacity)));
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        if (auto* atlas = compatBatch->getTextureAtlas()) {
            if (capacity > static_cast<ssize_t>(atlas->getCapacity())) {
                compatBatch->reserveCapacity(capacity);
            }
        }
    } else if (auto* atlas = self->getTextureAtlas()) {
        if (capacity > static_cast<ssize_t>(atlas->getCapacity())) {
            self->reserveCapacity(capacity);
        }
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_increaseAtlasCapacity(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        if (compatBatch->getTextureAtlas()) {
            compatBatch->increaseAtlasCapacity();
        }
        lua_pushboolean(L, 1);
        return 1;
    }
    if (self->getTextureAtlas()) {
        self->increaseAtlasCapacity();
        lua_pushboolean(L, 1);
    } else {
        lua_pushboolean(L, 0);
    }
    return 1;
}

int hook_SpriteBatchNode_insertQuadFromSprite(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* sprite = lb::getAxObject<ax::Sprite>(L, 2);
    const ssize_t index = (lua_gettop(L) >= 3 && lua_isnumber(L, 3))
        ? static_cast<ssize_t>(lua_tointeger(L, 3))
        : -1;
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        auto* atlas = compatBatch->getTextureAtlas();
        const ssize_t cap = atlas
            ? static_cast<ssize_t>(atlas->getCapacity())
            : ax::GClientSpriteBatchNode::kDefaultCapacity;
        const bool inBounds = (index >= 0 && index < cap);
        if (sprite && static_cast<const ax::Node*>(sprite) != static_cast<const ax::Node*>(compatBatch) &&
            sprite->getParent() == nullptr && inBounds) {
            compatBatch->addChild(sprite, sprite->getLocalZOrder(), sprite->getTag());
        }
        lua_settop(L, 1);
        return 1;
    }
    auto* atlas = self->getTextureAtlas();
    auto* batchTex = self->getTexture();
    if (sprite && static_cast<const ax::Node*>(sprite) != static_cast<const ax::Node*>(self) && atlas &&
        index >= 0 && index <= static_cast<ssize_t>(atlas->getTotalQuads()) &&
        sprite->getTexture() && batchTex &&
        sprite->getTexture()->getBackendTexture() != nullptr &&
        sprite->getTexture()->getBackendTexture() == batchTex->getBackendTexture()) {
        const bool needReparent = (sprite->getParent() != nullptr);
        if (needReparent) {
            sprite->retain();
            sprite->removeFromParentAndCleanup(false);
        }
        self->insertQuadFromSprite(sprite, index);
        if (needReparent) {
            sprite->release();
        }
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_appendChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        if (child && child != compatBatch && child->getParent() != compatBatch) {
            const bool needReparent = (child->getParent() != nullptr);
            if (needReparent) {
                child->retain();
                child->removeFromParentAndCleanup(false);
            }
            compatBatch->addChild(child, child->getLocalZOrder(), child->getTag());
            if (needReparent) {
                child->release();
            }
        }
        lua_settop(L, 1);
        return 1;
    }
    auto* sp = dynamic_cast<ax::Sprite*>(child);
    auto* batchTex = self->getTexture();
    if (sp && static_cast<const ax::Node*>(sp) != static_cast<const ax::Node*>(self) && self->getTextureAtlas() &&
        sp->getTexture() && batchTex &&
        sp->getTexture()->getBackendTexture() != nullptr &&
        sp->getTexture()->getBackendTexture() == batchTex->getBackendTexture()) {
        const bool needReparent = (sp->getParent() != nullptr);
        if (needReparent) {
            sp->retain();
            sp->removeFromParentAndCleanup(false);
        }
        self->appendChild(sp);
        if (needReparent) {
            sp->release();
        }
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_removeSpriteFromAtlas(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* child = lb::getAxObject<ax::Node>(L, 2);
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        if (child && child->getParent() == compatBatch) {
            compatBatch->removeChild(child, true);
        }
        lua_settop(L, 1);
        return 1;
    }
    auto* sp = dynamic_cast<ax::Sprite*>(child);
    auto* atlas = self->getTextureAtlas();
    if (sp && atlas && sp->getBatchNode() == self) {
        const ssize_t atlasIdx = sp->getAtlasIndex();
        if (atlasIdx >= 0 && atlasIdx < static_cast<ssize_t>(atlas->getTotalQuads())) {
            self->removeSpriteFromAtlas(sp);
        }
    }
    lua_settop(L, 1);
    return 1;
}

ssize_t safeEdgeAtlasIndex(ax::Sprite* sprite, bool lowest) {
    ax::Sprite* cur = sprite;
    while (cur) {
        const auto& children = cur->getChildren();
        if (children.empty()) {
            return cur->getAtlasIndex();
        }
        ax::Node* edge = lowest ? children.front() : children.back();
        auto* next = dynamic_cast<ax::Sprite*>(edge);
        if (!next) {
            return cur->getAtlasIndex();
        }
        cur = next;
    }
    return -1;
}

ssize_t safeRebuildIndexCountOnly(ax::Sprite* parent, ssize_t index) {
    if (!parent) return index;
    const auto& children = parent->getChildren();
    for (const auto& child : children) {
        if (auto* sp = dynamic_cast<ax::Sprite*>(child)) {
            if (sp->getLocalZOrder() < 0) {
                index = safeRebuildIndexCountOnly(sp, index);
            }
        }
    }
    index++;
    for (const auto& child : children) {
        if (auto* sp = dynamic_cast<ax::Sprite*>(child)) {
            if (sp->getLocalZOrder() >= 0) {
                index = safeRebuildIndexCountOnly(sp, index);
            }
        }
    }
    return index;
}

bool allDescendantsAreSprites(const ax::Node* node) {
    if (!node) return false;
    for (const auto* child : node->getChildren()) {
        if (!dynamic_cast<const ax::Sprite*>(child) || !allDescendantsAreSprites(child)) {
            return false;
        }
    }
    return true;
}

int hook_SpriteBatchNode_removeChildAtIndex(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    const ssize_t idx = (lua_gettop(L) >= 2 && lua_isnumber(L, 2))
        ? static_cast<ssize_t>(lua_tointeger(L, 2))
        : -1;
    const bool doCleanup = (lua_gettop(L) >= 3) ? lb::optBool(L, 3, true) : true;
    const auto& children = self->getChildren();
    if (idx >= 0 && idx < children.size()) {
        ax::Node* child = children.at(idx);
        if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
            compatBatch->removeChild(child, doCleanup);
        } else if (self->getTextureAtlas() != nullptr) {
            if (auto* sp = dynamic_cast<ax::Sprite*>(child)) {
                if (sp->getBatchNode() == self) {
                    self->removeChild(sp, doCleanup);
                }
            }
        }
    }
    lua_settop(L, 1);
    return 1;
}

int hook_SpriteBatchNode_atlasIndexForChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* sprite = lb::getAxObject<ax::Sprite>(L, 2);
    const int nZ = (lua_gettop(L) >= 3 && lua_isnumber(L, 3))
        ? static_cast<int>(lua_tointeger(L, 3))
        : 0;
    if (!sprite) {
        lua_pushinteger(L, 0);
        return 1;
    }
    if (dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        ssize_t safeIdx = 0;
        if (sprite->getParent() == self) {
            const ssize_t found = self->getChildren().getIndex(sprite);
            if (found >= 0) safeIdx = found;
        }
        lua_pushinteger(L, static_cast<lua_Integer>(safeIdx));
        return 1;
    }
    if (sprite->getParent() != self || self->getTextureAtlas() == nullptr) {
        lua_pushinteger(L, 0);
        return 1;
    }
    for (const auto* sibling : self->getChildren()) {
        if (!dynamic_cast<const ax::Sprite*>(sibling)) {
            lua_pushinteger(L, 0);
            return 1;
        }
    }
    lua_pushinteger(L, static_cast<lua_Integer>(self->atlasIndexForChild(sprite, nZ)));
    return 1;
}

int hook_SpriteBatchNode_lowestAtlasIndexInChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* sprite = lb::getAxObject<ax::Sprite>(L, 2);
    if (!sprite) {
        lua_pushinteger(L, -1);
        return 1;
    }
    if (!dynamic_cast<ax::GClientSpriteBatchNode*>(self) && self->getTextureAtlas() == nullptr) {
        lua_pushinteger(L, -1);
        return 1;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(safeEdgeAtlasIndex(sprite, true)));
    return 1;
}

int hook_SpriteBatchNode_highestAtlasIndexInChild(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* sprite = lb::getAxObject<ax::Sprite>(L, 2);
    if (!sprite) {
        lua_pushinteger(L, -1);
        return 1;
    }
    if (!dynamic_cast<ax::GClientSpriteBatchNode*>(self) && self->getTextureAtlas() == nullptr) {
        lua_pushinteger(L, -1);
        return 1;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(safeEdgeAtlasIndex(sprite, false)));
    return 1;
}

int hook_SpriteBatchNode_rebuildIndexInOrder(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* parent = lb::getAxObject<ax::Sprite>(L, 2);
    const ssize_t index = (lua_gettop(L) >= 3 && lua_isnumber(L, 3))
        ? static_cast<ssize_t>(lua_tointeger(L, 3))
        : 0;
    if (!parent || index < 0) {
        lua_pushinteger(L, static_cast<lua_Integer>(index));
        return 1;
    }
    if (dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        lua_pushinteger(L, static_cast<lua_Integer>(safeRebuildIndexCountOnly(parent, index)));
        return 1;
    }
    if (self->getTextureAtlas() != nullptr &&
        index < self->getChildren().size() &&
        allDescendantsAreSprites(parent)) {
        lua_pushinteger(L, static_cast<lua_Integer>(self->rebuildIndexInOrder(parent, index)));
        return 1;
    }
    lua_pushinteger(L, static_cast<lua_Integer>(index));
    return 1;
}

int hook_SpriteBatchNode_addSpriteWithoutQuad(lua_State* L) {
    auto* self = lb::getAxObject<ax::SpriteBatchNode>(L, 1);
    if (!self) return 0;
    auto* child = lb::getAxObject<ax::Sprite>(L, 2);
    const int z = lb::optInt(L, 3, 0);
    const int aTag = lb::optInt(L, 4, 0);
    if (!child || static_cast<const ax::Node*>(child) == static_cast<const ax::Node*>(self)) {
        lua_settop(L, 1);
        return 1;
    }
    if (auto* compatBatch = dynamic_cast<ax::GClientSpriteBatchNode*>(self)) {
        if (child->getParent() == compatBatch) {
            compatBatch->reorderChild(child, z);
            if (lua_gettop(L) >= 4 && lua_isnumber(L, 4)) {
                child->setTag(aTag);
            }
        } else {
            const bool needReparent = (child->getParent() != nullptr);
            if (needReparent) {
                child->retain();
                child->removeFromParentAndCleanup(false);
            }
            compatBatch->addChild(child, z, aTag);
            if (needReparent) {
                child->release();
            }
        }
        lua_settop(L, 1);
        return 1;
    }
    auto* batchTex = self->getTexture();
    if (self->getTextureAtlas() != nullptr &&
        child->getTexture() && batchTex &&
        child->getTexture()->getBackendTexture() != nullptr &&
        child->getTexture()->getBackendTexture() == batchTex->getBackendTexture()) {
        if (child->getParent() == self) {
            self->reorderChild(child, z);
            if (lua_gettop(L) >= 4 && lua_isnumber(L, 4)) {
                child->setTag(aTag);
            }
        } else {
            const bool needReparent = (child->getParent() != nullptr);
            if (needReparent) {
                child->retain();
                child->removeFromParentAndCleanup(false);
            }
            self->addSpriteWithoutQuad(child, z, aTag);
            if (needReparent) {
                child->release();
            }
        }
    }
    lua_settop(L, 1);
    return 1;
}
int hook_LoadingBar_loadTexture(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::LoadingBar>(L, [](auto* s, const std::string& p, auto rt) { s->loadTexture(p, rt); });
}
int hook_Layout_setBackGroundImage(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::Layout>(L, [](auto* s, const std::string& p, auto rt) { s->setBackGroundImage(p, rt); });
}
int hook_Button_loadTextureNormal(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::Button>(L, [](auto* s, const std::string& p, auto rt) { s->loadTextureNormal(p, rt); });
}
int hook_Button_loadTexturePressed(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::Button>(L, [](auto* s, const std::string& p, auto rt) { s->loadTexturePressed(p, rt); });
}
int hook_Button_loadTextureDisabled(lua_State* L) {
    return hookWidgetLoadTexImpl<ax::ui::Button>(L, [](auto* s, const std::string& p, auto rt) { s->loadTextureDisabled(p, rt); });
}

int hook_Button_loadTextures(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Button>(L, 1);
    if (!self) return 0;
    const bool hasType = lua_isnumber(L, 5) != 0;
    const int expType = static_cast<int>(lua_tointeger(L, 5));
    auto applySlot = [&](int argIdx, auto&& call) {
        if (const char* raw = lua_tostring(L, argIdx); raw && *raw) {
            std::string path;
            const auto rt = resolveWidgetTexArg(raw, expType, hasType, path);
            if (!path.empty()) call(path, rt);
        }
    };
    applySlot(2, [&](const std::string& p, auto rt) { self->loadTextureNormal(p, rt); });
    applySlot(3, [&](const std::string& p, auto rt) { self->loadTexturePressed(p, rt); });
    applySlot(4, [&](const std::string& p, auto rt) { self->loadTextureDisabled(p, rt); });
    return 0;
}

void readStrokeColorAndSize(lua_State* L, ax::Color4B& outColor, int& outSize) {
    ax::Color3B c = ax::Color3B::BLACK;
    readLuaColor3B(L, 2, c);
    outColor = ax::Color4B(c.r, c.g, c.b, 255);
    outSize = lua_isnumber(L, 3) ? (std::max)(1, static_cast<int>(std::round(lua_tonumber(L, 3)))) : 2;
}

template <typename NodeT>
int hookEnableOutline(lua_State* L) {
    if (auto* self = lb::getAxObject<NodeT>(L, 1)) {
        ax::Color4B color;
        int sz = 2;
        readStrokeColorAndSize(L, color, sz);
        self->enableOutline(color, sz);
    }
    return 0;
}

template <typename NodeT>
int hookDisableOutline(lua_State* L) {
    if (auto* self = lb::getAxObject<NodeT>(L, 1)) {
        self->disableEffect(ax::LabelEffect::OUTLINE);
    }
    return 0;
}

int hook_Button_enableTitleStroke(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::Button>(L, 1)) {
        if (auto* tr = self->getTitleRenderer()) {
            ax::Color4B color;
            int sz = 2;
            readStrokeColorAndSize(L, color, sz);
            tr->enableOutline(color, sz);
        }
    }
    return 0;
}

int hook_Button_disableTitleStroke(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::Button>(L, 1)) {
        if (auto* tr = self->getTitleRenderer()) tr->disableEffect(ax::LabelEffect::OUTLINE);
    }
    return 0;
}

int hook_Button_setTitleOffsetPosition(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::Button>(L, 1)) {
        if (auto* tr = self->getTitleRenderer()) {
            ax::Vec2 delta(0.0f, 0.0f);
            if (!readLuaVec2(L, 2, delta)) {
                delta.x = static_cast<float>(lua_tonumber(L, 2));
                delta.y = static_cast<float>(lua_tonumber(L, 3));
            }
            tr->setPosition(tr->getPositionX() + delta.x, tr->getPositionY() + delta.y);
        }
    }
    return 0;
}

int hook_Button_setTitleOffsetY(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::Button>(L, 1)) {
        if (auto* tr = self->getTitleRenderer()) {
            tr->setPositionY(tr->getPositionY() + static_cast<float>(lua_tonumber(L, 2)));
        }
    }
    return 0;
}

const char* resolveCanonicalToluaTypeName(std::string_view rawName) noexcept {
    struct TypeAlias {
        std::string_view legacy;
        const char*      canonical;
    };
    static constexpr TypeAlias kAliases[] = {
        {"Widget", "axui.Widget"},
        {"UIWidget", "axui.Widget"},
        {"Layout", "axui.Layout"},
        {"UILayout", "axui.Layout"},
        {"Panel", "axui.Layout"},
        {"UIPanel", "axui.Layout"},
        {"Button", "axui.Button"},
        {"UIButton", "axui.Button"},
        {"TextButton", "axui.Button"},
        {"CheckBox", "axui.CheckBox"},
        {"UICheckBox", "axui.CheckBox"},
        {"ImageView", "axui.ImageView"},
        {"UIImageView", "axui.ImageView"},
        {"LoadingBar", "axui.LoadingBar"},
        {"UILoadingBar", "axui.LoadingBar"},
        {"Slider", "axui.Slider"},
        {"UISlider", "axui.Slider"},
        {"TextField", "axui.TextField"},
        {"UITextField", "axui.TextField"},
        {"ScrollView", "axui.ScrollView"},
        {"UIScrollView", "axui.ScrollView"},
        {"DragPanel", "axui.ScrollView"},
        {"ListView", "axui.ListView"},
        {"UIListView", "axui.ListView"},
        {"PageView", "axui.PageView"},
        {"UIPageView", "axui.PageView"},
        {"Label", "axui.Text"},
        {"UILabel", "axui.Text"},
        {"Text", "axui.Text"},
        {"TextArea", "axui.Text"},
        {"LabelAtlas", "axui.TextAtlas"},
        {"UILabelAtlas", "axui.TextAtlas"},
        {"TextAtlas", "axui.TextAtlas"},
        {"LabelBMFont", "axui.TextBMFont"},
        {"UILabelBMFont", "axui.TextBMFont"},
        {"TextBMFont", "axui.TextBMFont"},
        {"RichText", "RichText"},
        {"UIRichText", "RichText"},
        {"CCScale9Sprite", "axui.Scale9Sprite"},
        {"Scale9Sprite", "axui.Scale9Sprite"},
        {"CCEditBox", "axui.EditBox"},
        {"EditBox", "axui.EditBox"},
        {"CCLabelTTF", "ax.Label"},
        {"CCLabelBMFont", "ax.Label"},
        {"CCNode", "ax.Node"},
        {"Node", "ax.Node"},
        {"CCNodeRGBA", "ax.Node"},
        {"CCLayer", "ax.Layer"},
        {"Layer", "ax.Layer"},
        {"CCLayerRGBA", "ax.Layer"},
        {"CCLayerColor", "ax.LayerColor"},
        {"CCLayerGradient", "ax.LayerGradient"},
        {"CCScene", "ax.Scene"},
        {"Scene", "ax.Scene"},
        {"CCSprite", "ax.Sprite"},
        {"Sprite", "ax.Sprite"},
        {"CCSpriteBatchNode", "ax.SpriteBatchNode"},
        {"SpriteBatchNode", "ax.SpriteBatchNode"},
        {"CCProgressTimer", "ax.ProgressTimer"},
        {"CCClippingNode", "ax.ClippingNode"},
        {"CCTMXTiledMap", "ax.TMXTiledMap"},
        {"CCParticleSystemQuad", "ax.ParticleSystemQuad"},
        {"CCArmature", "ccs.Armature"},
        {"Armature", "ccs.Armature"},
        {"CCArmatureAnimation", "ccs.ArmatureAnimation"},
        {"ArmatureAnimation", "ccs.ArmatureAnimation"},
        {"CCBone", "ccs.Bone"},
        {"Bone", "ccs.Bone"},
        {"CCSkin", "ccs.Skin"},
        {"Skin", "ccs.Skin"},
        {"CCBatchNode", "ccs.BatchNode"},
        {"BatchNode", "ccs.BatchNode"},
        {"UILayer", "TouchGroup"},
    };
    for (const auto& entry : kAliases) {
        if (entry.legacy == rawName) return entry.canonical;
    }
    return nullptr;
}

// Fixes Axmol tolua_bnd_cast stack bug (tolua_map.c:412 + tolua_push.c:25): when `target` has no
// registered metatable in LUA_REGISTRYINDEX (e.g. Node::getDescription() -> "<Node | Tag = -1"),
// `tolua_pushusertype_internal` returns without pushing anything and `tolua_bnd_cast` returns arg 2
// (the typeName string!) instead of userdata. Maps legacy Cocos2d-x 2.2.6 class names, enforces RTTI
// guards on Widget/SpriteBatchNode, and preserves valid userdata when `target` is unknown.
int hook_tolua_cast(lua_State* L) {
    if (lua_isnil(L, 1)) {
        lua_pushnil(L);
        return 1;
    }
    if (lua_type(L, 1) != LUA_TUSERDATA) {
        lua_pushvalue(L, 1);
        return 1;
    }
    void* ptr = tolua_tousertype(L, 1, nullptr);
    if (!ptr) {
        lua_pushnil(L);
        return 1;
    }
    const char* rawTarget = lua_tostring(L, 2);
    if (!rawTarget || !*rawTarget || rawTarget[0] == '<') {
        lua_pushvalue(L, 1);
        return 1;
    }

    const char* mapped = resolveCanonicalToluaTypeName(rawTarget);
    const char* target = mapped ? mapped : rawTarget;

    luaL_getmetatable(L, target);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        if (target != rawTarget) {
            target = rawTarget;
            luaL_getmetatable(L, target);
            if (!lua_istable(L, -1)) {
                lua_pop(L, 1);
                lua_pushvalue(L, 1);
                return 1;
            }
            lua_pop(L, 1);
        } else {
            lua_pushvalue(L, 1);
            return 1;
        }
    } else {
        lua_pop(L, 1);
    }

    const std::string_view tview(target);
    if (tview == "axui.Scale9Sprite") {
        if (!dynamic_cast<ax::ui::Scale9Sprite*>(static_cast<ax::Object*>(ptr))) {
            lua_pushvalue(L, 1);
            return 1;
        }
    } else if (tview.starts_with("axui.")) {
        if (!dynamic_cast<ax::ui::Widget*>(static_cast<ax::Object*>(ptr))) {
            lua_pushvalue(L, 1);
            return 1;
        }
    } else if (tview == "RichText") {
        if (!dynamic_cast<ax::ui::RichText*>(static_cast<ax::Object*>(ptr))) {
            lua_pushvalue(L, 1);
            return 1;
        }
    } else if (tview == "ax.SpriteBatchNode") {
        if (!dynamic_cast<ax::SpriteBatchNode*>(static_cast<ax::Object*>(ptr))) {
            lua_pushvalue(L, 1);
            return 1;
        }
    }

    const int topBefore = lua_gettop(L);
    tolua_pushusertype(L, ptr, target);
    if (lua_gettop(L) <= topBefore || !lua_isuserdata(L, -1)) {
        lua_settop(L, topBefore);
        lua_pushvalue(L, 1);
    }
    return 1;
}

int hook_Text_enableShadow(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::Text>(L, 1)) {
        ax::Color3B c = ax::Color3B::BLACK;
        readLuaColor3B(L, 2, c);
        ax::Vec2 offset(2.0f, -2.0f);
        readLuaVec2(L, 3, offset);
        self->enableShadow(ax::Color4B(c.r, c.g, c.b, 255), offset);
    }
    return 0;
}

int hook_Text_getStringLength(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::Text>(L, 1);
    lua_pushinteger(L, self ? static_cast<lua_Integer>(self->getString().size()) : 0);
    return 1;
}

void applyCompatShaderToNode(ax::Node* node, bool isGray, int depth = 0) {
    if (!node || depth > 5) return;
    if (auto* btn = dynamic_cast<ax::ui::Button*>(node)) {
        if (auto* r = btn->getRendererNormal())   applyCompatShaderToNode(r, isGray, depth + 1);
        if (auto* r = btn->getRendererClicked())  applyCompatShaderToNode(r, isGray, depth + 1);
        if (auto* r = btn->getRendererDisabled()) applyCompatShaderToNode(r, isGray, depth + 1);
        if (auto* r = btn->getTitleRenderer())    applyCompatShaderToNode(r, isGray, depth + 1);
        return;
    }

    ax::Node* target = node;
    if (auto* w = dynamic_cast<ax::ui::Widget*>(node)) {
        if (auto* vr = w->getVirtualRenderer(); vr && vr != node) target = vr;
    }

    if (auto* s9 = dynamic_cast<ax::ui::Scale9Sprite*>(target)) {
        s9->setState(isGray ? ax::ui::Scale9Sprite::State::GRAY : ax::ui::Scale9Sprite::State::NORMAL);
    } else if (auto* sp = dynamic_cast<ax::Sprite*>(target)) {
        sp->setProgramState(isGray ? ax::backend::ProgramType::GRAY_SCALE
                                   : ax::backend::ProgramType::POSITION_TEXTURE_COLOR);
    } else if (auto* bone = dynamic_cast<cocostudio::Bone*>(target)) {
        if (auto* disp = bone->getDisplayRenderNode(); disp && disp != target) {
            applyCompatShaderToNode(disp, isGray, depth + 1);
        }
        for (ax::Node* child : bone->getChildren()) {
            if (child && child != target) applyCompatShaderToNode(child, isGray, depth + 1);
        }
    } else if (auto* arm = dynamic_cast<cocostudio::Armature*>(target)) {
        for (const auto& kv : arm->getBoneDic()) {
            if (kv.second) applyCompatShaderToNode(kv.second, isGray, depth + 1);
        }
    } else if (auto* skel = dynamic_cast<spine::SkeletonRenderer*>(target)) {
        skel->setProgramState(isGray ? ax::backend::ProgramType::GRAY_SCALE
                                     : ax::backend::ProgramType::POSITION_TEXTURE_COLOR);
    }
}

int hook_Node_setShaderWithVertexShaderByteArray(lua_State* L) {
    if (auto* node = lb::getAxObject<ax::Node>(L, 1)) {
        const char* fsh = lua_tostring(L, 3);
        const std::string_view fsrc(fsh ? fsh : "");
        const bool isGray = (fsrc.find("0.2126") != std::string_view::npos) ||
                            (fsrc.find("0.7152") != std::string_view::npos) ||
                            (fsrc.find("0.299") != std::string_view::npos) ||
                            (fsrc.find("0.189") != std::string_view::npos) ||
                            (fsrc == "GRAY");
        applyCompatShaderToNode(node, isGray, 0);
    }
    if (lua_gettop(L) >= 1) {
        lua_pushvalue(L, 1);
        return 1;
    }
    return 0;
}

int hook_Node_getTextHeight(lua_State* L) {
    if (auto* txt = lb::getAxObject<ax::ui::Text>(L, 1)) {
        lua_pushnumber(L, txt->getVirtualRendererSize().height);
        return 1;
    }
    if (auto* rt = lb::getAxObject<ax::ui::RichText>(L, 1)) {
        rt->formatText();
        lua_pushnumber(L, rt->getContentSize().height);
        return 1;
    }
    if (auto* n = lb::getAxObject<ax::Node>(L, 1)) {
        lua_pushnumber(L, n->getContentSize().height);
        return 1;
    }
    lua_pushnumber(L, 0.0);
    return 1;
}

// ============================================================================
// RichText Bindings (Cocos2d-x 2.2.6 Global RichText/RichElement* -> ax::ui::RichText)
// ============================================================================

void readRichElemCommonArgs(lua_State* L, int& outTag, ax::Color3B& outColor, uint8_t& outOpacity) {
    outTag = static_cast<int>(lua_tointeger(L, 2));
    outColor = ax::Color3B::WHITE;
    readLuaColor3B(L, 3, outColor);
    outOpacity = lua_isnumber(L, 4)
        ? static_cast<uint8_t>(std::clamp<int>(static_cast<int>(lua_tointeger(L, 4)), 0, 255))
        : 255;
}

int lua_RichElementText_create(lua_State* L) {
    int tag = 0; ax::Color3B color; uint8_t opacity = 255;
    readRichElemCommonArgs(L, tag, color, opacity);
    const char* text = lua_tostring(L, 5);
    const char* font = lua_tostring(L, 6);
    std::string resolvedFont = (font && *font) ? font : "Arial";
    if (font && *font && !ax::FileUtils::getInstance()->isFileExist(resolvedFont)) {
        const std::string inFonts = std::string("fonts/") + font;
        if (ax::FileUtils::getInstance()->isFileExist(inFonts)) resolvedFont = inFonts;
    }
    const float fsize = lua_isnumber(L, 7) ? static_cast<float>(lua_tonumber(L, 7)) : 20.0f;
    pushAxObj(L, ax::ui::RichElementText::create(
        tag, color, opacity, text ? text : "", resolvedFont, fsize), "RichElementText");
    return 1;
}

int lua_RichElementImage_create(lua_State* L) {
    int tag = 0; ax::Color3B color; uint8_t opacity = 255;
    readRichElemCommonArgs(L, tag, color, opacity);
    std::string path;
    const auto rt = resolveWidgetTexArg(lua_tostring(L, 5), 0, false, path);
    pushAxObj(L, ax::ui::RichElementImage::create(tag, color, opacity, path, "", rt), "RichElementImage");
    return 1;
}

int lua_RichElementCustomNode_create(lua_State* L) {
    int tag = 0; ax::Color3B color; uint8_t opacity = 255;
    readRichElemCommonArgs(L, tag, color, opacity);
    auto* node = lb::getAxObject<ax::Node>(L, 5);
    if (!node) node = ax::Node::create();
    pushAxObj(L, ax::ui::RichElementCustomNode::create(tag, color, opacity, node), "RichElementCustomNode");
    return 1;
}

int lua_RichElementNewLine_create(lua_State* L) {
    int tag = 0; ax::Color3B color; uint8_t opacity = 255;
    readRichElemCommonArgs(L, tag, color, opacity);
    pushAxObj(L, ax::ui::RichElementNewLine::create(tag, color, opacity), "RichElementNewLine");
    return 1;
}

int lua_RichText_create(lua_State* L) {
    pushAxObj(L, ax::ui::RichText::create(), "RichText");
    return 1;
}

int lua_RichText_insertElement(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::RichText>(L, 1);
    auto* elem = lb::getAxObject<ax::ui::RichElement>(L, 2);
    if (self && elem) self->insertElement(elem, static_cast<int>(lua_tointeger(L, 3)));
    return 0;
}

int lua_RichText_pushBackElement(lua_State* L) {
    auto* self = lb::getAxObject<ax::ui::RichText>(L, 1);
    auto* elem = lb::getAxObject<ax::ui::RichElement>(L, 2);
    if (self && elem) self->pushBackElement(elem);
    return 0;
}

int lua_RichText_removeElement(lua_State* L) {
    if (auto* self = lb::getAxObject<ax::ui::RichText>(L, 1)) {
        if (lua_isnumber(L, 2)) self->removeElement(static_cast<int>(lua_tointeger(L, 2)));
        else if (auto* elem = lb::getAxObject<ax::ui::RichElement>(L, 2)) self->removeElement(elem);
    }
    return 0;
}

void registerRichTextBindingsInternal(lua_State* L) {
    tolua_open(L);
    tolua_module(L, nullptr, 0);
    tolua_beginmodule(L, nullptr);

    registerToluaClass(L, "RichElement", "ax.Object", {});

    static constexpr luaL_Reg kTextCreate[] = {{"create", lua_RichElementText_create}};
    static constexpr luaL_Reg kImgCreate[]  = {{"create", lua_RichElementImage_create}};
    static constexpr luaL_Reg kCustCreate[]    = {{"create", lua_RichElementCustomNode_create}};
    static constexpr luaL_Reg kNewLineCreate[] = {{"create", lua_RichElementNewLine_create}};
    registerToluaClass(L, "RichElementText", "RichElement", kTextCreate);
    registerToluaClass(L, "RichElementImage", "RichElement", kImgCreate);
    registerToluaClass(L, "RichElementCustomNode", "RichElement", kCustCreate);
    registerToluaClass(L, "RichElementNewLine", "RichElement", kNewLineCreate);

    static constexpr luaL_Reg kRichTextFuncs[] = {
        {"create", lua_RichText_create},
        {"insertElement", lua_RichText_insertElement},
        {"pushBackElement", lua_RichText_pushBackElement},
        {"removeElement", lua_RichText_removeElement},
        {"setVerticalSpace", lb::bindAxMethod<&ax::ui::RichText::setVerticalSpace>},
        {"formatText", lb::bindAxMethod<&ax::ui::RichText::formatText>},
        {"getTextHeight", hook_Node_getTextHeight},
    };
    registerToluaClass(L, "RichText", "axui.Widget", kRichTextFuncs);

    tolua_endmodule(L);
}

// ============================================================================
// SpineLuaAnimation (Powered by Axmol Spine 4.2 Runtime on Converted 4.1 Assets)
// ============================================================================

class GClientSpineTextureLoader final : public spine::TextureLoader {
public:
    explicit GClientSpineTextureLoader(std::string atlasFilePath)
        : m_atlasFilePath(std::move(atlasFilePath)) {}

    void load(spine::AtlasPage& page, const spine::String& path) override {
        page.texture = nullptr;
        auto* dir = ax::Director::getInstance();
        auto* texCache = dir ? dir->getTextureCache() : nullptr;
        if (!texCache) return;

        const std::string rawTex = path.buffer() ? path.buffer() : "";
        std::vector<std::string> baseList =
            gclient::assets::PlistbLoader::ResolveSpriteSheetCandidates(rawTex, m_atlasFilePath);
        std::vector<std::string> candidates;
        for (const std::string& base : baseList) {
            for (const std::string& cand :
                 gclient::assets::PlistbLoader::BuildTextureCandidatePaths(base)) {
                if (std::find(candidates.begin(), candidates.end(), cand) == candidates.end()) {
                    candidates.push_back(cand);
                }
            }
        }

        ax::Texture2D* texture = nullptr;
        if (auto* fu = ax::FileUtils::getInstance()) {
            for (const std::string& cand : candidates) {
                const std::string conv = gclient::compat::ResolveConvertedAssetPath(cand);
                const std::string full = fu->fullPathForFilename(conv);
                if (!full.empty() && fu->isFileExist(full)) {
                    texture = texCache->addImage(full);
                    if (texture) break;
                }
            }
        }
        if (!texture) return;

        texture->retain();
        auto mapFilter = [](spine::TextureFilter f) -> ax::backend::SamplerFilter {
            switch (f) {
                case spine::TextureFilter_Nearest:
                case spine::TextureFilter_MipMapNearestNearest:
                case spine::TextureFilter_MipMapLinearNearest:
                    return ax::backend::SamplerFilter::NEAREST;
                default:
                    return ax::backend::SamplerFilter::LINEAR;
            }
        };
        auto mapWrap = [](spine::TextureWrap w) -> ax::backend::SamplerAddressMode {
            return w == spine::TextureWrap_ClampToEdge
                       ? ax::backend::SamplerAddressMode::CLAMP_TO_EDGE
                       : ax::backend::SamplerAddressMode::REPEAT;
        };
        ax::Texture2D::TexParams texParams(
            mapFilter(page.minFilter),
            mapFilter(page.magFilter),
            mapWrap(page.uWrap),
            mapWrap(page.vWrap));
        texture->setTexParameters(texParams);

        page.texture = texture;
        if (texture->getPixelsWide() > 0) page.width = texture->getPixelsWide();
        if (texture->getPixelsHigh() > 0) page.height = texture->getPixelsHigh();
    }

    void unload(void* texture) override {
        if (texture) {
            static_cast<ax::Texture2D*>(texture)->release();
        }
    }

private:
    std::string m_atlasFilePath;
};

struct CachedSpineAsset {
    std::string                                        jsonPath;
    std::string                                        atlasPath;
    float                                              scale         = 1.0f;
    bool                                               loadAttempted = false;
    std::unique_ptr<GClientSpineTextureLoader>         textureLoader;
    std::unique_ptr<spine::Atlas>                      atlas;
    std::unique_ptr<spine::AxmolAtlasAttachmentLoader> attachmentLoader;
    std::unique_ptr<spine::SkeletonData>               skeletonData;

    ~CachedSpineAsset() {
        skeletonData.reset();
        attachmentLoader.reset();
        atlas.reset();
        textureLoader.reset();
    }
};

std::unordered_map<std::string, std::shared_ptr<CachedSpineAsset>> g_spineCache;

std::string resolveSpinePath(const char* rawPath, const char* preferredExt) {
    if (!rawPath || !*rawPath) return {};
    const std::string norm = gclient::assets::NormalizeAssetPath(rawPath);
    auto* fu = ax::FileUtils::getInstance();
    if (fu && fu->isFileExist(norm)) return norm;

    const std::string conv = gclient::compat::ResolveConvertedAssetPath(norm);
    if (fu && fu->isFileExist(conv)) return conv;

    if (preferredExt && *preferredExt) {
        const std::string alt = gclient::assets::ReplaceFileExtension(norm, preferredExt);
        if (fu && fu->isFileExist(alt)) return alt;
    }
    if (std::string_view(preferredExt ? preferredExt : "") == ".json") {
        const std::string skelAlt = gclient::assets::ReplaceFileExtension(norm, ".skel");
        if (fu && fu->isFileExist(skelAlt)) return skelAlt;
    }
    return conv;
}

bool ensureSpineAssetLoaded(CachedSpineAsset& entry) {
    if (entry.skeletonData != nullptr) return true;
    if (entry.loadAttempted) return false;
    entry.loadAttempted = true;

    if (entry.jsonPath.empty() || entry.atlasPath.empty()) return false;

    unsigned long atlasSize = 0;
    std::unique_ptr<unsigned char[]> atlasBuf(
        gclient::assets::LoadAndDecryptFileData(entry.atlasPath, &atlasSize, nullptr));
    if (!atlasBuf || atlasSize == 0) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "Spine",
            "Spine atlas missing or unreadable: '%s' (for skeleton '%s')",
            entry.atlasPath.c_str(),
            entry.jsonPath.c_str());
        return false;
    }

    auto texLoader = std::make_unique<GClientSpineTextureLoader>(entry.atlasPath);
    auto atlas = std::make_unique<spine::Atlas>(
        reinterpret_cast<const char*>(atlasBuf.get()),
        static_cast<int>(atlasSize),
        "",
        texLoader.get(),
        true);
    atlasBuf.reset();

    auto& pages = atlas->getPages();
    if (pages.size() == 0) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "Spine",
            "Spine atlas parsed 0 pages: '%s'",
            entry.atlasPath.c_str());
        return false;
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        if (!pages[i] || pages[i]->texture == nullptr) {
            gclient::diagnostics::CrashAndTelemetry::log(
                gclient::diagnostics::LogLevel::Warn,
                "Spine",
                "Spine atlas page texture missing in '%s' (page '%s')",
                entry.atlasPath.c_str(),
                (pages[i] && pages[i]->name.buffer()) ? pages[i]->name.buffer() : "");
            return false;
        }
    }

    unsigned long skelSize = 0;
    std::unique_ptr<unsigned char[]> skelBuf(
        gclient::assets::LoadAndDecryptFileData(entry.jsonPath, &skelSize, nullptr));
    if (!skelBuf || skelSize == 0) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "Spine",
            "Spine skeleton missing or unreadable: '%s'",
            entry.jsonPath.c_str());
        return false;
    }

    auto attachmentLoader = std::make_unique<spine::AxmolAtlasAttachmentLoader>(atlas.get());
    const float effScale = entry.scale > 0.0f ? entry.scale : 1.0f;

    size_t bomOff = (skelSize >= 3 && skelBuf[0] == 0xEFu && skelBuf[1] == 0xBBu && skelBuf[2] == 0xBFu)
                        ? 3u
                        : 0u;
    const std::string_view trimmed = gclient::common::trimAscii(std::string_view(
        reinterpret_cast<const char*>(skelBuf.get() + bomOff),
        static_cast<size_t>(skelSize) - bomOff));
    const bool looksLikeJson =
        !gclient::common::endsWithAsciiCI(entry.jsonPath, ".skel") &&
        !trimmed.empty() && trimmed.front() == '{';

    spine::SkeletonData* parsedData = nullptr;
    std::string parseError;
    if (looksLikeJson) {
        const std::string_view rawJsonView(
            reinterpret_cast<const char*>(skelBuf.get() + bomOff),
            static_cast<size_t>(skelSize) - bomOff);
        std::string normalizedJson;
        std::string rawFallback;
        gclient::assets::SpineJsonCompatReport compatReport;
        const char* jsonPtr = nullptr;
        if (gclient::assets::NormalizeSpineJsonFor42(rawJsonView, normalizedJson, &compatReport)) {
            jsonPtr = normalizedJson.c_str();
            if (compatReport.versionRewritten) {
                gclient::diagnostics::CrashAndTelemetry::log(
                    gclient::diagnostics::LogLevel::Info,
                    "Spine",
                    "Normalized Spine JSON '%s' from version '%s' to '%s' (bonesInherit=%zu, curves=%zu, legacy=%zu)",
                    entry.jsonPath.c_str(),
                    compatReport.sourceVersion.empty() ? "unspecified" : compatReport.sourceVersion.c_str(),
                    compatReport.targetVersion.c_str(),
                    compatReport.bonesInheritFixed,
                    compatReport.curvesNormalized,
                    compatReport.legacyUpgrades);
            }
        } else {
            rawFallback.assign(rawJsonView.data(), rawJsonView.size());
            jsonPtr = rawFallback.c_str();
        }
        spine::SkeletonJson jsonReader(attachmentLoader.get());
        jsonReader.setScale(effScale);
        parsedData = jsonReader.readSkeletonData(jsonPtr);
        if (!parsedData && jsonReader.getError().buffer()) {
            parseError = jsonReader.getError().buffer();
        }
    } else {
        spine::SkeletonBinary binReader(attachmentLoader.get());
        binReader.setScale(effScale);
        parsedData = binReader.readSkeletonData(skelBuf.get(), static_cast<int>(skelSize));
        if (!parsedData && binReader.getError().buffer()) {
            parseError = binReader.getError().buffer();
        }
    }
    skelBuf.reset();

    if (!parsedData) {
        gclient::diagnostics::CrashAndTelemetry::log(
            gclient::diagnostics::LogLevel::Warn,
            "Spine",
            "Failed to parse Spine skeleton '%s' (atlas '%s'): %s — using safe placeholder node",
            entry.jsonPath.c_str(),
            entry.atlasPath.c_str(),
            parseError.empty() ? "incompatible or malformed skeleton data" : parseError.c_str());
        return false;
    }

    entry.textureLoader    = std::move(texLoader);
    entry.atlas            = std::move(atlas);
    entry.attachmentLoader = std::move(attachmentLoader);
    entry.skeletonData.reset(parsedData);
    return true;
}

void invokeSpineTrackHandler(int handler, int trackIndex, int loopCount, bool passLoopCount) {
    if (handler == 0) return;
    auto* eng = ax::LuaEngine::getInstance();
    auto* stack = eng ? eng->getLuaStack() : nullptr;
    if (!stack) return;
    stack->pushInt(trackIndex);
    if (passLoopCount) {
        stack->pushInt(loopCount);
        stack->executeFunctionByHandler(handler, 2);
    } else {
        stack->executeFunctionByHandler(handler, 1);
    }
}

void invokeSpineEventLuaHandler(
    int handler,
    const char* eventName,
    int trackIndex,
    const char* animName,
    int intVal,
    float floatVal,
    const char* strVal)
{
    if (handler == 0) return;
    auto* eng = ax::LuaEngine::getInstance();
    auto* stack = eng ? eng->getLuaStack() : nullptr;
    lua_State* L = stack ? stack->getLuaState() : nullptr;
    if (!stack || !L) return;

    // Cocos2d-x 2.2.6 SpineLuaAnimation FRAME_EVENT signature expected by HeroSpineSprite.lua:
    // handler(trackIndex, { type="event", trackIndex=..., animation=..., eventData={ name, intValue, floatValue, stringValue } })
    stack->pushInt(trackIndex);
    lua_newtable(L);
    lua_pushstring(L, "event");                    lua_setfield(L, -2, "type");
    lua_pushinteger(L, trackIndex);                lua_setfield(L, -2, "trackIndex");
    lua_pushstring(L, animName ? animName : "");   lua_setfield(L, -2, "animation");
    lua_pushinteger(L, 0);                         lua_setfield(L, -2, "loopCount");
    lua_newtable(L);
    lua_pushstring(L, eventName ? eventName : ""); lua_setfield(L, -2, "name");
    lua_pushinteger(L, intVal);                    lua_setfield(L, -2, "intValue");
    lua_pushnumber(L, floatVal);                   lua_setfield(L, -2, "floatValue");
    lua_pushstring(L, strVal ? strVal : "");       lua_setfield(L, -2, "stringValue");
    lua_setfield(L, -2, "eventData");
    stack->executeFunctionByHandler(handler, 2);
}

class GClientSpineAnimation final : public spine::SkeletonAnimation {
public:
    explicit GClientSpineAnimation(std::shared_ptr<CachedSpineAsset> asset = nullptr)
        : spine::SkeletonAnimation(), m_cachedAsset(std::move(asset)) {
        // Explicitly zero-initialize all protected SkeletonRenderer & SkeletonAnimation
        // fields left uninitialized by Axmol's default Spine constructors so placeholder
        // instances are completely deterministic across update/draw/destruction.
        _ownsSkeletonData       = false;
        _ownsSkeleton           = false;
        _ownsAtlas              = false;
        _atlas                  = nullptr;
        _attachmentLoader       = nullptr;
        _premultipliedAlpha     = true;
        _skeleton               = nullptr;
        _clipper                = nullptr;
        _twoColorTint           = false;
        _state                  = nullptr;
        _ownsAnimationStateData = false;
        _updateOnlyIfVisible    = false;
        _firstDraw              = false;
    }

    static GClientSpineAnimation* createPlaceholder() {
        auto* dummy = new GClientSpineAnimation();
        dummy->ax::Node::init();
        dummy->autorelease();
        return dummy;
    }

    static GClientSpineAnimation* createFromCachedAsset(
        const std::shared_ptr<CachedSpineAsset>& asset)
    {
        if (asset && ensureSpineAssetLoaded(*asset) && asset->skeletonData != nullptr) {
            auto* ret = new GClientSpineAnimation(asset);
            ret->ax::Node::init();
            ret->initWithData(asset->skeletonData.get(), /*ownsSkeletonData=*/false);
            if (ret->getSkeleton() != nullptr && ret->getState() != nullptr) {
                ret->bindInternalListeners();
                ret->autorelease();
                return ret;
            }
            delete ret;
        }
        return createPlaceholder();
    }

    static GClientSpineAnimation* createSafe(
        const std::string& jsonPath,
        const std::string& atlasPath,
        float scale)
    {
        const std::string rJson  = resolveSpinePath(jsonPath.c_str(), ".json");
        const std::string rAtlas = resolveSpinePath(atlasPath.c_str(), ".atlas");
        if (rJson.empty() || rAtlas.empty()) {
            return createPlaceholder();
        }
        const float effScale = scale > 0.0f ? scale : 1.0f;
        const std::string cacheKey =
            "__file__:" + rJson + "|" + rAtlas + "|" + std::to_string(effScale);
        auto& slot = g_spineCache[cacheKey];
        if (!slot) {
            slot = std::make_shared<CachedSpineAsset>();
            slot->jsonPath  = rJson;
            slot->atlasPath = rAtlas;
            slot->scale     = effScale;
        }
        return createFromCachedAsset(slot);
    }

    ~GClientSpineAnimation() override {
        releaseEngineScriptHandler(m_startHandler);
        releaseEngineScriptHandler(m_endHandler);
        releaseEngineScriptHandler(m_completeHandler);
        releaseEngineScriptHandler(m_eventHandler);
    }

    void update(float deltaTime) override {
        if (!_skeleton || !_state) return;
        this->retain();
        spine::SkeletonAnimation::update(deltaTime);
        this->release();
    }

    void draw(ax::Renderer* renderer, const ax::Mat4& transform, uint32_t transformFlags) override {
        if (!_skeleton || !_state) return;
        spine::SkeletonAnimation::draw(renderer, transform, transformFlags);
    }

    ax::Rect getBoundingBox() const override {
        if (!_skeleton) return ax::Rect::ZERO;
        return spine::SkeletonAnimation::getBoundingBox();
    }

    void setStartLuaHandler(int h) { releaseEngineScriptHandler(m_startHandler); m_startHandler = h; }
    void setEndLuaHandler(int h) { releaseEngineScriptHandler(m_endHandler); m_endHandler = h; }
    void setCompleteLuaHandler(int h) { releaseEngineScriptHandler(m_completeHandler); m_completeHandler = h; }
    void setEventLuaHandler(int h) { releaseEngineScriptHandler(m_eventHandler); m_eventHandler = h; }

    void triggerManualEvent(int trackIdx, const char* eventName, int intVal, float floatVal, const char* strVal) {
        const char* animName = "";
        if (getState()) {
            if (spine::TrackEntry* cur = getState()->getCurrent(static_cast<size_t>((std::max)(0, trackIdx)))) {
                if (cur->getAnimation()) animName = cur->getAnimation()->getName().buffer();
            }
        }
        invokeSpineEventLuaHandler(m_eventHandler, eventName, trackIdx, animName, intVal, floatVal, strVal);
    }

private:
    void bindInternalListeners() {
        setStartListener([this](spine::TrackEntry* entry) {
            if (entry && m_startHandler != 0) invokeSpineTrackHandler(m_startHandler, entry->getTrackIndex(), 0, false);
        });
        setEndListener([this](spine::TrackEntry* entry) {
            if (entry && m_endHandler != 0) invokeSpineTrackHandler(m_endHandler, entry->getTrackIndex(), 0, false);
        });
        setCompleteListener([this](spine::TrackEntry* entry) {
            if (!entry || m_completeHandler == 0) return;
            const int loops = static_cast<int>(std::floor(entry->getTrackTime() /
                (std::max)(0.0001f, entry->getAnimation() ? entry->getAnimation()->getDuration() : 1.0f))) + 1;
            invokeSpineTrackHandler(m_completeHandler, entry->getTrackIndex(), loops, true);
        });
        setEventListener([this](spine::TrackEntry* entry, spine::Event* event) {
            if (!entry || !event || m_eventHandler == 0) return;
            const char* evName = event->getData().getName().buffer();
            const char* anName = entry->getAnimation() ? entry->getAnimation()->getName().buffer() : "";
            const char* sVal   = event->getStringValue().buffer();
            invokeSpineEventLuaHandler(
                m_eventHandler, evName ? evName : "", entry->getTrackIndex(),
                anName ? anName : "", event->getIntValue(), event->getFloatValue(), sVal ? sVal : "");
        });
    }

    std::shared_ptr<CachedSpineAsset> m_cachedAsset;
    int m_startHandler    = 0;
    int m_endHandler      = 0;
    int m_completeHandler = 0;
    int m_eventHandler    = 0;
};

int pushSpineTrackTable(lua_State* L, const char* animName, int track, bool loop) {
    lua_newtable(L);
    lua_pushstring(L, animName ? animName : "");
    lua_setfield(L, -2, "animationName");
    lua_pushinteger(L, track);
    lua_setfield(L, -2, "trackIndex");
    lua_pushboolean(L, loop ? 1 : 0);
    lua_setfield(L, -2, "loop");
    return 1;
}

int lua_Spine_hasSkeletonData(lua_State* L) {
    const char* modelId = lua_tostring(L, 2);
    lua_pushboolean(L, (modelId && g_spineCache.count(modelId) > 0) ? 1 : 0);
    return 1;
}

int lua_Spine_setSkeletonDataToCache(lua_State* L) {
    const char* modelId   = lua_tostring(L, 2);
    const char* jsonPath  = lua_tostring(L, 3);
    const char* atlasPath = lua_tostring(L, 4);
    const float scale     = lua_isnumber(L, 5) ? static_cast<float>(lua_tonumber(L, 5)) : 1.0f;
    if (modelId && *modelId && jsonPath && atlasPath) {
        auto asset       = std::make_shared<CachedSpineAsset>();
        asset->jsonPath  = resolveSpinePath(jsonPath, ".json");
        asset->atlasPath = resolveSpinePath(atlasPath, ".atlas");
        asset->scale     = scale > 0.0f ? scale : 1.0f;
        (void)ensureSpineAssetLoaded(*asset);
        g_spineCache[modelId] = std::move(asset);
    }
    return 0;
}

int lua_Spine_createFromCache(lua_State* L) {
    const char* modelId = lua_tostring(L, 2);
    auto it = (modelId && *modelId) ? g_spineCache.find(modelId) : g_spineCache.end();
    auto* anim = (it != g_spineCache.end())
        ? GClientSpineAnimation::createFromCachedAsset(it->second)
        : GClientSpineAnimation::createPlaceholder();
    pushAxObj(L, anim, "SpineLuaAnimation");
    return 1;
}

int lua_Spine_createWithFile(lua_State* L) {
    const char* jsonPath  = lua_tostring(L, 2);
    const char* atlasPath = lua_tostring(L, 3);
    const float scale     = lua_isnumber(L, 4) ? static_cast<float>(lua_tonumber(L, 4)) : 1.0f;
    pushAxObj(L, GClientSpineAnimation::createSafe(
        jsonPath ? jsonPath : "", atlasPath ? atlasPath : "", scale), "SpineLuaAnimation");
    return 1;
}

int lua_Spine_removeSkeletonData(lua_State* L) {
    if (const char* modelId = lua_tostring(L, 2)) g_spineCache.erase(modelId);
    return 0;
}

int lua_Spine_removeAllSkeletonData(lua_State* /*L*/) {
    g_spineCache.clear();
    return 0;
}

int lua_Spine_getAnimationCount(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const int count = (self && self->getSkeleton() && self->getSkeleton()->getData())
        ? static_cast<int>(self->getSkeleton()->getData()->getAnimations().size())
        : 0;
    lua_pushinteger(L, count);
    return 1;
}

int lua_Spine_getAnimationName(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const int idx = static_cast<int>(lua_tointeger(L, 2));
    if (self && self->getSkeleton() && self->getSkeleton()->getData()) {
        auto& anims = self->getSkeleton()->getData()->getAnimations();
        if (idx >= 0 && static_cast<size_t>(idx) < anims.size() && anims[static_cast<size_t>(idx)]) {
            const char* n = anims[static_cast<size_t>(idx)]->getName().buffer();
            lua_pushstring(L, n ? n : "");
            return 1;
        }
    }
    lua_pushstring(L, "");
    return 1;
}

template <bool IsAdd>
int luaSpineSetOrAddAnimation(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const int track = (std::max)(0, static_cast<int>(lua_tointeger(L, 2)));
    const char* name = lua_tostring(L, 3);
    const bool loop = lua_toboolean(L, 4) != 0;
    if (self && name && self->getSkeleton() && self->getSkeleton()->getData() &&
        self->getSkeleton()->getData()->findAnimation(spine::String(name))) {
        if constexpr (IsAdd) {
            const float delay = lua_isnumber(L, 5) ? static_cast<float>(lua_tonumber(L, 5)) : 0.0f;
            self->addAnimation(track, name, loop, delay);
        } else {
            self->setAnimation(track, name, loop);
        }
        return pushSpineTrackTable(L, name, track, loop);
    }
    lua_pushnil(L);
    return 1;
}

int lua_Spine_setMix(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const char* from = lua_tostring(L, 2);
    const char* to   = lua_tostring(L, 3);
    if (self && self->getSkeleton() && self->getState() && from && to) {
        self->setMix(from, to, static_cast<float>(lua_tonumber(L, 4)));
    }
    return 0;
}

int lua_Spine_clearTrack(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const int track = lua_isnumber(L, 2) ? (std::max)(0, static_cast<int>(lua_tointeger(L, 2))) : 0;
    if (self && self->getSkeleton() && self->getState()) self->clearTrack(track);
    return 0;
}

template <auto Fn>
int luaSpineSkelVoid(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    if (self && self->getSkeleton() && self->getState()) (self->*Fn)();
    return 0;
}

int lua_Spine_updateWorldTransform(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    if (self && self->getSkeleton()) self->updateWorldTransform(spine::Physics_Update);
    return 0;
}

int lua_Spine_getCurrent(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const int track = lua_isnumber(L, 2) ? (std::max)(0, static_cast<int>(lua_tointeger(L, 2))) : 0;
    if (self && self->getState()) {
        if (spine::TrackEntry* cur = self->getState()->getCurrent(static_cast<size_t>(track))) {
            if (cur->getAnimation()) {
                return pushSpineTrackTable(L, cur->getAnimation()->getName().buffer(), track, cur->getLoop());
            }
        }
    }
    lua_pushnil(L);
    return 1;
}

int lua_Spine_setSkin(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const char* skin = lua_tostring(L, 2);
    bool ok = false;
    if (self && self->getSkeleton() && self->getSkeleton()->getData()) {
        if (!skin || !*skin) {
            self->setSkin(static_cast<const char*>(nullptr));
            self->getSkeleton()->setSlotsToSetupPose();
            ok = true;
        } else if (self->getSkeleton()->getData()->findSkin(spine::String(skin)) != nullptr) {
            self->setSkin(skin);
            self->getSkeleton()->setSlotsToSetupPose();
            ok = true;
        }
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
}

int lua_Spine_findBone(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const char* boneName = lua_tostring(L, 2);
    if (self && self->getSkeleton() && boneName && *boneName) {
        if (spine::Bone* b = self->findBone(boneName)) {
            lua_newtable(L);
            auto setNum = [&](const char* k, float v) { lua_pushnumber(L, v); lua_setfield(L, -2, k); };
            setNum("x", b->getX());
            setNum("y", b->getY());
            setNum("worldX", b->getWorldX());
            setNum("worldY", b->getWorldY());
            setNum("rotation", b->getRotation());
            setNum("scaleX", b->getScaleX());
            setNum("scaleY", b->getScaleY());
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int lua_Spine_setAttachment(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const char* slot = lua_tostring(L, 2);
    const char* att  = lua_isstring(L, 3) ? lua_tostring(L, 3) : "";
    lua_pushboolean(L, (self && self->getSkeleton() && slot && self->setAttachment(slot, att ? att : "")) ? 1 : 0);
    return 1;
}

int lua_Spine_boundingBox(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    const ax::Rect box = (self && self->getSkeleton()) ? self->getBoundingBox() : ax::Rect::ZERO;
    lua_getglobal(L, "CCRect");
    if (lua_isfunction(L, -1)) {
        lua_pushnumber(L, box.origin.x);
        lua_pushnumber(L, box.origin.y);
        lua_pushnumber(L, box.size.width);
        lua_pushnumber(L, box.size.height);
        if (lua_pcall(L, 4, 1, 0) == 0 && lua_istable(L, -1)) {
            return 1;
        }
    }
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushnumber(L, box.origin.x);    lua_setfield(L, -2, "x");
    lua_pushnumber(L, box.origin.y);    lua_setfield(L, -2, "y");
    lua_pushnumber(L, box.size.width);  lua_setfield(L, -2, "width");
    lua_pushnumber(L, box.size.height); lua_setfield(L, -2, "height");
    lua_newtable(L);
    lua_pushnumber(L, box.origin.x);    lua_setfield(L, -2, "x");
    lua_pushnumber(L, box.origin.y);    lua_setfield(L, -2, "y");
    lua_setfield(L, -2, "origin");
    lua_newtable(L);
    lua_pushnumber(L, box.size.width);  lua_setfield(L, -2, "width");
    lua_pushnumber(L, box.size.height); lua_setfield(L, -2, "height");
    lua_setfield(L, -2, "size");
    return 1;
}

int lua_Spine_update(lua_State* L) {
    auto* self = lb::getAxObject<spine::SkeletonAnimation>(L, 1);
    if (self && self->getSkeleton() && self->getState()) {
        self->update(static_cast<float>(lua_tonumber(L, 2)));
    }
    return 0;
}

int lua_Spine_triggerEvent(lua_State* L) {
    if (auto* self = lb::getAxObject<GClientSpineAnimation>(L, 1)) {
        const char* ev = lua_tostring(L, 3);
        const char* sVal = lua_tostring(L, 6);
        if (ev && *ev) {
            self->triggerManualEvent(
                static_cast<int>(lua_tointeger(L, 2)), ev,
                static_cast<int>(lua_tointeger(L, 4)),
                static_cast<float>(lua_tonumber(L, 5)),
                sVal ? sVal : "");
        }
    }
    return 0;
}

template <void (GClientSpineAnimation::*SetFn)(int)>
int luaSpineSetListener(lua_State* L) {
    if (auto* self = lb::getAxObject<GClientSpineAnimation>(L, 1)) {
        const int fnIdx = lua_isfunction(L, 3) ? 3 : (lua_isfunction(L, 2) ? 2 : 0);
        (self->*SetFn)(fnIdx > 0 ? toluafix_ref_function(L, fnIdx, 0) : 0);
    }
    return 0;
}

void registerSpineBindings(lua_State* L) {
    tolua_open(L);
    tolua_module(L, nullptr, 0);
    tolua_beginmodule(L, nullptr);

    static constexpr luaL_Reg kSpineFuncs[] = {
        {"hasSkeletonData", lua_Spine_hasSkeletonData},
        {"setSkeletonDataToCache", lua_Spine_setSkeletonDataToCache},
        {"createFromCache", lua_Spine_createFromCache},
        {"createWithFile", lua_Spine_createWithFile},
        {"removeSkeletonData", lua_Spine_removeSkeletonData},
        {"removeAllSkeletonData", lua_Spine_removeAllSkeletonData},
        {"getAnimationCount", lua_Spine_getAnimationCount},
        {"getAnimationName", lua_Spine_getAnimationName},
        {"setAnimation", luaSpineSetOrAddAnimation<false>},
        {"addAnimation", luaSpineSetOrAddAnimation<true>},
        {"setMix", lua_Spine_setMix},
        {"clearTrack", lua_Spine_clearTrack},
        {"clearTracks", luaSpineSkelVoid<&spine::SkeletonAnimation::clearTracks>},
        {"setToSetupPose", luaSpineSkelVoid<&spine::SkeletonAnimation::setToSetupPose>},
        {"setBonesToSetupPose", luaSpineSkelVoid<&spine::SkeletonAnimation::setBonesToSetupPose>},
        {"setSlotsToSetupPose", luaSpineSkelVoid<&spine::SkeletonAnimation::setSlotsToSetupPose>},
        {"updateWorldTransform", lua_Spine_updateWorldTransform},
        {"setTimeScale", lb::bindAxMethod<&spine::SkeletonAnimation::setTimeScale>},
        {"getCurrent", lua_Spine_getCurrent},
        {"pause", lb::bindAxMethod<&spine::SkeletonAnimation::pause>},
        {"resume", lb::bindAxMethod<&spine::SkeletonAnimation::resume>},
        {"setSkin", lua_Spine_setSkin},
        {"findBone", lua_Spine_findBone},
        {"setAttachment", lua_Spine_setAttachment},
        {"boundingBox", lua_Spine_boundingBox},
        {"getBoundingBox", lua_Spine_boundingBox},
        {"update", lua_Spine_update},
        {"triggerEvent", lua_Spine_triggerEvent},
        {"setLuaStartListener", luaSpineSetListener<&GClientSpineAnimation::setStartLuaHandler>},
        {"setLuaEndListener", luaSpineSetListener<&GClientSpineAnimation::setEndLuaHandler>},
        {"setLuaCompleteListener", luaSpineSetListener<&GClientSpineAnimation::setCompleteLuaHandler>},
        {"setLuaEventListener", luaSpineSetListener<&GClientSpineAnimation::setEventLuaHandler>},
        {"setStartListener", luaSpineSetListener<&GClientSpineAnimation::setStartLuaHandler>},
        {"setEndListener", luaSpineSetListener<&GClientSpineAnimation::setEndLuaHandler>},
        {"setCompleteListener", luaSpineSetListener<&GClientSpineAnimation::setCompleteLuaHandler>},
        {"setEventListener", luaSpineSetListener<&GClientSpineAnimation::setEventLuaHandler>},
    };
    registerToluaClass(L, "SpineLuaAnimation", "ax.Node", kSpineFuncs);
    tolua_endmodule(L);

    lua_newtable(L);
    lua_getglobal(L, "SpineLuaAnimation");
    lua_pushvalue(L, -1);
    lua_setfield(L, -3, "SpineLuaAnimation");
    lua_setfield(L, -2, "SkeletonAnimation");
    lua_setglobal(L, "spine");
}

void wrapMetatableMethods(lua_State* L, const char* typeName, std::span<const luaL_Reg> hooks) {
    luaL_getmetatable(L, typeName);
    if (lua_istable(L, -1)) {
        for (const auto& h : hooks) {
            if (!h.name || !h.func) continue;
            lua_pushstring(L, h.name);
            lua_rawget(L, -2);
            lua_pushstring(L, h.name);
            lua_pushvalue(L, -2);
            lua_remove(L, -3);
            lua_pushcclosure(L, h.func, 1);
            lua_rawset(L, -3);
        }
    }
    lua_pop(L, 1);
}

void rawSetTableMethods(lua_State* L, const char* nsName, const char* clsName, std::span<const luaL_Reg> hooks) {
    lua_getglobal(L, nsName);
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, clsName);
        if (lua_istable(L, -1)) {
            for (const auto& h : hooks) {
                if (!h.name || !h.func) continue;
                lua_pushstring(L, h.name);
                lua_pushcfunction(L, h.func);
                lua_rawset(L, -3);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

} // namespace

// ============================================================================
// Public Entry Points
// ============================================================================

void UnscheduleAllLuaScriptEntries() {
    std::vector<int> entries;
    {
        std::lock_guard<std::mutex> lock(g_luaScriptEntriesMutex);
        entries.assign(g_activeLuaScriptEntries.begin(), g_activeLuaScriptEntries.end());
        g_activeLuaScriptEntries.clear();
    }
    if (entries.empty()) return;
    if (auto* dir = ax::Director::getInstance()) {
        if (auto* sched = dir->getScheduler()) {
            for (int id : entries) sched->unscheduleScriptEntry(static_cast<unsigned int>(id));
        }
    }
}

void RescheduleLuaHelpersCallbacks() {
    const std::vector<DeferredArmatureAsyncCallback*> snapshot = g_pendingArmatureCallbacks;
    for (auto* cb : snapshot) {
        if (cb) cb->ensureOnScheduler();
    }
}

void ResetLuaHelpersForSoftRestart(bool clearSpineCache) {
    UnscheduleAllLuaScriptEntries();

    const std::vector<DeferredArmatureAsyncCallback*> pendingArmatures = g_pendingArmatureCallbacks;
    g_pendingArmatureCallbacks.clear();
    for (auto* cb : pendingArmatures) {
        if (cb) cb->cancelAndRelease();
    }

    std::vector<int> staleTimerRefs;
    CTimer* oldTimer = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_timerTrackerMutex);
        staleTimerRefs.swap(g_pendingTimerLuaRefs);
        oldTimer = g_sharedTimerInstance;
        g_sharedTimerInstance = new CTimer();
    }
    if (oldTimer) {
        if (auto* dir = ax::Director::getInstance()) {
            if (auto* sched = dir->getScheduler()) sched->unscheduleAllForTarget(oldTimer);
        }
        oldTimer->release();
    }
    for (int ref : staleTimerRefs) {
        releaseEngineScriptHandler(ref);
    }

    std::vector<std::string> handlerNames;
    {
        std::lock_guard<std::mutex> lock(g_luaFuncsNamesMutex);
        handlerNames.assign(g_registeredLuaFuncNames.begin(), g_registeredLuaFuncNames.end());
    }
    if (CLuaFuncs* luaFuncs = CLuaFuncs::sharedLuaFuncs()) {
        for (const std::string& name : handlerNames) luaFuncs->removeHandler(name.c_str());
    }

    if (clearSpineCache) g_spineCache.clear();
}

void InstallNetworkResilienceHook(lua_State* L) {
    gclient::bindings::InstallNetworkResilienceHookImpl(L);
}

void RegisterAssetLoaderHooks(lua_State* L) {
    if (!L) return;

    InstallNetworkResilienceHook(L);

    static constexpr luaL_Reg kFileUtilsHooks[] = {{"isFileExist", hook_FileUtils_isFileExist}};
    static constexpr luaL_Reg kSchedulerHooks[] = {
        {"scheduleScriptFunc", hook_Scheduler_scheduleScriptFunc},
        {"unscheduleScriptEntry", hook_Scheduler_unscheduleScriptEntry},
    };
    static constexpr luaL_Reg kTexCacheHooks[] = {
        {"addImage", hook_TextureCache_addImage},
        {"removeTextureForKey", hook_TextureCache_removeTextureForKey},
        {"getTextureForKey", hook_TextureCache_getTextureForKey},
        {"textureForKey", hook_TextureCache_getTextureForKey},
    };
    static constexpr luaL_Reg kSpriteFrameHooks[] = {
        {"addSpriteFrames", hook_SpriteFrameCache_addSpriteFrames},
        {"addSpriteFramesWithFile", hook_SpriteFrameCache_addSpriteFrames},
        {"addSpriteFramesWithBinary", hook_SpriteFrameCache_addSpriteFrames},
        {"removeSpriteFramesFromFile", hook_SpriteFrameCache_removeSpriteFramesFromFile},
        {"getSpriteFrameByName", hook_SpriteFrameCache_getSpriteFrameByName},
        {"spriteFrameByName", hook_SpriteFrameCache_getSpriteFrameByName},
    };
    static constexpr luaL_Reg kGuiReaderHooks[] = {
        {"widgetFromJsonFile", hook_GUIReader_widgetFromJsonFile},
        {"widgetFromPbFile", hook_GUIReader_widgetFromJsonFile},
    };
    static constexpr luaL_Reg kSceneReaderHooks[] = {
        {"createNodeWithSceneFile", hook_SceneReader_createNodeWithSceneFile},
    };
    static constexpr luaL_Reg kArmDataHooks[] = {
        {"addArmatureFileInfo", hook_addArmatureFileInfo},
        {"addArmatureFileInfoAsync", hook_addArmatureFileInfoAsync},
        {"removeArmatureFileInfo", hook_removeArmatureFileInfo},
    };
    static constexpr luaL_Reg kArmAnimHooks[] = {
        {"setMovementLoopByName", hook_ArmatureAnimation_setMovementLoopByName},
        {"stop", hook_ArmatureAnimation_stop},
        {"pause", hook_ArmatureAnimation_pause},
        {"resume", hook_ArmatureAnimation_resume},
        {"playWithIndex", hook_ArmatureAnimation_playWithIndex},
    };
    static constexpr luaL_Reg kArmatureHooks[] = {
        {"create", hook_Armature_create},
        {"getParent", hook_Node_getParent},
        {"setLocalZOrder", hook_Node_setLocalZOrder},
        {"setZOrder", hook_Node_setLocalZOrder},
        {"removeFromParent", hook_Node_removeFromParentAndCleanup},
        {"removeFromParentAndCleanup", hook_Node_removeFromParentAndCleanup},
    };
    static constexpr luaL_Reg kHelperHooks[] = {
        {"seekWidgetByName", hook_Helper_seekWidgetByName},
        {"seekWidgetByTag", hook_Helper_seekWidgetByTag},
    };
    static constexpr luaL_Reg kDirectorHooks[] = {{"getCurrentTime", hook_Director_getCurrentTime}};
    static constexpr luaL_Reg kNodeHooks[]     = {
        {"getParent", hook_Node_getParent},
        {"setLocalZOrder", hook_Node_setLocalZOrder},
        {"setZOrder", hook_Node_setLocalZOrder},
        {"reorderChild", hook_Node_reorderChild},
        {"removeFromParent", hook_Node_removeFromParentAndCleanup},
        {"removeFromParentAndCleanup", hook_Node_removeFromParentAndCleanup},
        {"getTextHeight", hook_Node_getTextHeight},
        {"setShaderWithVertexShaderByteArray", hook_Node_setShaderWithVertexShaderByteArray},
    };
    static constexpr luaL_Reg kSpriteHooks[]   = {
        {"create", hookCreateSpriteLike<ax::Sprite, "ax.Sprite">},
        {"createWithSpriteFrameName", hookCreateWithFrameNameLike<ax::Sprite, "ax.Sprite", true>},
    };
    static constexpr luaL_Reg kScale9Hooks[] = {
        {"create", hookCreateSpriteLike<ax::ui::Scale9Sprite, "axui.Scale9Sprite">},
        {"createWithSpriteFrameName", hookCreateWithFrameNameLike<ax::ui::Scale9Sprite, "axui.Scale9Sprite", false>},
    };
    static constexpr luaL_Reg kLabelHooks[] = {
        {"enableStroke", hookEnableOutline<ax::Label>},
        {"disableStroke", hookDisableOutline<ax::Label>},
        {"getTextHeight", hook_Node_getTextHeight},
    };

    wrapMetatableMethods(L, "ax.FileUtils", kFileUtilsHooks);
    wrapMetatableMethods(L, "ax.Scheduler", kSchedulerHooks);
    wrapMetatableMethods(L, "ax.TextureCache", kTexCacheHooks);
    wrapMetatableMethods(L, "ax.SpriteFrameCache", kSpriteFrameHooks);
    wrapMetatableMethods(L, "ccs.GUIReader", kGuiReaderHooks);
    wrapMetatableMethods(L, "ccs.SceneReader", kSceneReaderHooks);
    wrapMetatableMethods(L, "ccs.ArmatureDataManager", kArmDataHooks);
    wrapMetatableMethods(L, "ccs.ArmatureAnimation", kArmAnimHooks);
    wrapMetatableMethods(L, "ccs.Armature", kArmatureHooks);
    wrapMetatableMethods(L, "axui.Helper", kHelperHooks);
    wrapMetatableMethods(L, "ax.Director", kDirectorHooks);
    static constexpr luaL_Reg kRootShaderHooks[] = {
        {"setShaderWithVertexShaderByteArray", hook_Node_setShaderWithVertexShaderByteArray},
    };
    for (const char* rootMt : {"tolua_commonclass", "ax.Object", "CCObject"}) {
        wrapMetatableMethods(L, rootMt, kRootShaderHooks);
    }
    wrapMetatableMethods(L, "ax.Node", kNodeHooks);
    wrapMetatableMethods(L, "ax.Sprite", kSpriteHooks);
    wrapMetatableMethods(L, "axui.Scale9Sprite", kScale9Hooks);
    wrapMetatableMethods(L, "ax.Label", kLabelHooks);

    static constexpr luaL_Reg kWidgetCommonHooks[] = {
        {"clone", hook_Widget_clone},
        {"addChild", hook_Widget_addChild},
        {"removeChild", hook_Widget_removeChild},
        {"removeChildByTag", hook_Widget_removeChildByTag},
        {"removeChildByName", hook_Widget_removeChildByName},
        {"removeAllChildren", hook_Widget_removeAllChildren},
        {"removeAllChildrenWithCleanup", hook_Widget_removeAllChildren},
        {"getChildByName", hook_Widget_getChildByName},
        {"getChildByTag", hook_Widget_getChildByTag},
        {"getChildren", hook_Widget_getChildren},
        {"getChildrenCount", hook_Widget_getChildrenCount},
        {"getParent", hook_Node_getParent},
        {"getWidgetParent", hook_Widget_getWidgetParent},
        {"setLocalZOrder", hook_Node_setLocalZOrder},
        {"setZOrder", hook_Node_setLocalZOrder},
        {"reorderChild", hook_Node_reorderChild},
        {"removeFromParent", hook_Node_removeFromParentAndCleanup},
        {"removeFromParentAndCleanup", hook_Node_removeFromParentAndCleanup},
        {"addNode", hook_Widget_addNode},
        {"removeNode", hook_Widget_removeNode},
        {"removeNodeByTag", hook_Widget_removeNodeByTag},
        {"removeAllNodes", hook_Widget_removeAllNodes},
        {"getNodeByTag", hook_Widget_getNodeByTag},
        {"getNodes", hook_Widget_getNodes},
        {"getTextHeight", hook_Node_getTextHeight},
    };
    for (const char* t : {
             "axui.Widget", "axui.Layout", "axui.Button", "axui.AbstractCheckButton",
             "axui.CheckBox", "axui.RadioButton", "axui.RadioButtonGroup", "axui.ImageView",
             "axui.Text", "axui.TextAtlas", "axui.TextBMFont", "axui.LoadingBar",
             "axui.Slider", "axui.TextField", "axui.ScrollView", "axui.ListView",
             "axui.PageView", "axui.HBox", "axui.VBox", "axui.RelativeBox",
             "axui.EditBox", "axui.TabHeader", "axui.TabControl", "axui.RichText"}) {
        wrapMetatableMethods(L, t, kWidgetCommonHooks);
    }

    static constexpr luaL_Reg kImageViewHooks[]  = {
        {"loadTexture", hook_ImageView_loadTexture},
        {"setTextureRect", hook_ImageView_setTextureRect},
        {"setFlipX", hook_ImageView_setFlippedX},
        {"setFlippedX", hook_ImageView_setFlippedX},
        {"setFlipY", hook_ImageView_setFlippedY},
        {"setFlippedY", hook_ImageView_setFlippedY},
        {"isFlipX", hook_ImageView_isFlippedX},
        {"isFlippedX", hook_ImageView_isFlippedX},
        {"isFlipY", hook_ImageView_isFlippedY},
        {"isFlippedY", hook_ImageView_isFlippedY},
    };
    static constexpr luaL_Reg kBatchNodeHooks[] = {{"create", hook_BatchNode_create}};
    static constexpr luaL_Reg kSpriteBatchNodeHooks[] = {
        {"create", hook_SpriteBatchNode_create},
        {"createWithTexture", hook_SpriteBatchNode_createWithTexture},
        {"new", hook_SpriteBatchNode_new},
        {"initWithTexture", hook_SpriteBatchNode_initWithTexture},
        {"initWithFile", hook_SpriteBatchNode_initWithFile},
        {"addChild", hook_SpriteBatchNode_addChild},
        {"removeChild", hook_SpriteBatchNode_removeChild},
        {"removeAllChildrenWithCleanup", hook_SpriteBatchNode_removeAllChildrenWithCleanup},
        {"removeAllChildren", hook_SpriteBatchNode_removeAllChildrenWithCleanup},
        {"reorderChild", hook_SpriteBatchNode_reorderChild},
        {"getTextureAtlas", hook_SpriteBatchNode_getTextureAtlas},
        {"setTextureAtlas", hook_SpriteBatchNode_setTextureAtlas},
        {"reserveCapacity", hook_SpriteBatchNode_reserveCapacity},
        {"increaseAtlasCapacity", hook_SpriteBatchNode_increaseAtlasCapacity},
        {"insertQuadFromSprite", hook_SpriteBatchNode_insertQuadFromSprite},
        {"appendChild", hook_SpriteBatchNode_appendChild},
        {"removeSpriteFromAtlas", hook_SpriteBatchNode_removeSpriteFromAtlas},
        {"removeChildAtIndex", hook_SpriteBatchNode_removeChildAtIndex},
        {"atlasIndexForChild", hook_SpriteBatchNode_atlasIndexForChild},
        {"lowestAtlasIndexInChild", hook_SpriteBatchNode_lowestAtlasIndexInChild},
        {"highestAtlasIndexInChild", hook_SpriteBatchNode_highestAtlasIndexInChild},
        {"rebuildIndexInOrder", hook_SpriteBatchNode_rebuildIndexInOrder},
        {"addSpriteWithoutQuad", hook_SpriteBatchNode_addSpriteWithoutQuad},
    };
    static constexpr luaL_Reg kLoadingBarHooks[] = {{"loadTexture", hook_LoadingBar_loadTexture}};
    static constexpr luaL_Reg kLayoutBgHooks[]   = {{"setBackGroundImage", hook_Layout_setBackGroundImage}};
    static constexpr luaL_Reg kButtonHooks[]     = {
        {"loadTextures", hook_Button_loadTextures},
        {"loadTextureNormal", hook_Button_loadTextureNormal},
        {"loadTexturePressed", hook_Button_loadTexturePressed},
        {"loadTextureDisabled", hook_Button_loadTextureDisabled},
        {"enableTitleStroke", hook_Button_enableTitleStroke},
        {"disableTitleStroke", hook_Button_disableTitleStroke},
        {"setTitleOffsetPosition", hook_Button_setTitleOffsetPosition},
        {"setTitleOffsetY", hook_Button_setTitleOffsetY},
    };
    static constexpr luaL_Reg kTextHooks[] = {
        {"enableStroke", hookEnableOutline<ax::ui::Text>},
        {"disableStroke", hookDisableOutline<ax::ui::Text>},
        {"enableShadow", hook_Text_enableShadow},
        {"getStringLength", hook_Text_getStringLength},
    };

    wrapMetatableMethods(L, "axui.ImageView", kImageViewHooks);
    wrapMetatableMethods(L, "ccs.BatchNode", kBatchNodeHooks);
    wrapMetatableMethods(L, "ax.SpriteBatchNode", kSpriteBatchNodeHooks);

    static constexpr luaL_Reg kSpriteBatchNodeClassHooks[] = {
        {"create", hook_SpriteBatchNode_create},
        {"createWithTexture", hook_SpriteBatchNode_createWithTexture},
        {"new", hook_SpriteBatchNode_new},
    };
    rawSetTableMethods(L, "ccs", "BatchNode", kBatchNodeHooks);
    rawSetTableMethods(L, "ax", "Sprite", kSpriteHooks);
    rawSetTableMethods(L, "ax", "SpriteFrameCache", kSpriteFrameHooks);
    rawSetTableMethods(L, "ax", "SpriteBatchNode", kSpriteBatchNodeClassHooks);
    rawSetTableMethods(L, "axui", "Scale9Sprite", kScale9Hooks);
    wrapMetatableMethods(L, "axui.LoadingBar", kLoadingBarHooks);
    for (const char* t : {"axui.Layout", "axui.ScrollView", "axui.ListView", "axui.PageView"}) {
        wrapMetatableMethods(L, t, kLayoutBgHooks);
    }
    wrapMetatableMethods(L, "axui.Button", kButtonHooks);
    wrapMetatableMethods(L, "axui.Text", kTextHooks);

    lua_getglobal(L, "tolua");
    if (lua_istable(L, -1)) {
        lua_pushcfunction(L, hook_tolua_cast);
        lua_setfield(L, -2, "cast");
    }
    lua_pop(L, 1);

    registerRichTextBindingsInternal(L);
    wrapMetatableMethods(L, "RichText", kWidgetCommonHooks);
    registerSpineBindings(L);
    wrapMetatableMethods(L, "SpineLuaAnimation", kNodeHooks);
}
