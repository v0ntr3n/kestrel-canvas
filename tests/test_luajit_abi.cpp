// ============================================================================
// tests/test_luajit_abi.cpp
// LuaJIT 2.1 x64 C API / ABI Compatibility, JIT Engine Mode, Error Unwinding,
// Bytecode Round-Trip, Lua 2.2.6 Compat Shim, CRT Hygiene, and AMF3 Suite.
// ============================================================================

#include "TestHarness.h"
#include "compat/Lua226CompatShim.h"
#include "net/Amf3Module.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
#include "lualib.h"
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct ScopedLuaVm {
    lua_State* L = nullptr;

    ScopedLuaVm() : L(luaL_newstate()) {
        if (L != nullptr) {
            luaL_openlibs(L);
        }
    }
    ScopedLuaVm(const ScopedLuaVm&) = delete;
    ScopedLuaVm& operator=(const ScopedLuaVm&) = delete;
    ~ScopedLuaVm() {
        if (L != nullptr) {
            lua_close(L);
        }
    }

    bool evalExpectString(const char* script, const char* expected, const char* tag) const {
        if (luaL_loadstring(L, script) != 0 || lua_pcall(L, 0, 1, 0) != 0) {
            std::fprintf(stderr, "[%s] %s\n", tag, lua_tostring(L, -1));
            return false;
        }
        const char* actual = lua_tostring(L, -1);
        const bool match = (actual != nullptr && std::strcmp(actual, expected) == 0);
        lua_pop(L, 1);
        return match && (lua_gettop(L) == 0);
    }
};

extern "C" int nativeCallbackRaiseError(lua_State* L) {
    const char* msg = luaL_optstring(L, 1, "default_native_error");
    return luaL_error(L, "native_c_boundary_error:%s", msg);
}

extern "C" int nativeCallbackMultiplyAdd(lua_State* L) {
    const lua_Number a = luaL_checknumber(L, 1);
    const lua_Number b = luaL_checknumber(L, 2);
    const lua_Number c = luaL_checknumber(L, 3);
    lua_pushnumber(L, a * b + c);
    return 1;
}

int dumpWriterToVector(lua_State* /*L*/, const void* p, size_t sz, void* ud) {
    auto* buf = static_cast<std::vector<char>*>(ud);
    const auto* bytes = static_cast<const char*>(p);
    buf->insert(buf->end(), bytes, bytes + sz);
    return 0;
}

bool testLuaJitVmBootJitModeAndStackAbi() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);
    CHECK_ABI(LUA_VERSION_NUM == 501);
    CHECK_ABI(luaJIT_setmode(vm.L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_ON) == 1);

    lua_getglobal(vm.L, "jit");
    CHECK_ABI(lua_istable(vm.L, -1));
    lua_getfield(vm.L, -1, "version");
    CHECK_ABI(lua_isstring(vm.L, -1));
    const std::string jitVer = lua_tostring(vm.L, -1);
    std::printf("       Active VM: %s (sizeof(void*)=%zu)\n", jitVer.c_str(), sizeof(void*));
    CHECK_ABI(jitVer.find("LuaJIT") != std::string::npos);

    lua_getfield(vm.L, -2, "version_num");
    const lua_Integer jitVerNum = lua_tointeger(vm.L, -1);
    if constexpr (sizeof(void*) == 8) {
        CHECK_ABI(jitVerNum >= 20100);
    } else {
        CHECK_ABI(jitVerNum >= 20001);
    }
    lua_pop(vm.L, 3);

    lua_register(vm.L, "c_mul_add", &nativeCallbackMultiplyAdd);
    const char* jitScript =
        "local acc = 0\n"
        "for i = 1, 10000 do\n"
        "    acc = c_mul_add(i, 2.5, acc)\n"
        "end\n"
        "return acc\n";
    CHECK_ABI(luaL_loadstring(vm.L, jitScript) == 0);
    CHECK_ABI(lua_pcall(vm.L, 0, 1, 0) == 0);
    REQUIRE_NEAR(lua_tonumber(vm.L, -1), 125012500.0, 0.5);
    lua_pop(vm.L, 1);
    CHECK_ABI(lua_gettop(vm.L) == 0);
    return true;
}

bool testLuaJitErrorUnwindAndBytecodeRoundTrip() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);
    lua_register(vm.L, "c_raise", &nativeCallbackRaiseError);

    const char* protectedScript =
        "local ok, err = xpcall(function() return c_raise('boom_42') end, debug.traceback)\n"
        "assert(not ok)\n"
        "assert(type(err) == 'string' and string.find(err, 'native_c_boundary_error:boom_42', 1, true))\n"
        "return 'unwound_cleanly'\n";
    CHECK_ABI(vm.evalExpectString(protectedScript, "unwound_cleanly", "Unwind"));

    const char* chunkSrc =
        "local t = {10, 20, 30, label = 'kestrel'}\n"
        "return t[1] + t[2] + t[3] .. ':' .. t.label\n";
    CHECK_ABI(luaL_loadstring(vm.L, chunkSrc) == 0);
    std::vector<char> bytecode;
    CHECK_ABI(lua_dump(vm.L, &dumpWriterToVector, &bytecode) == 0);
    lua_pop(vm.L, 1);
    CHECK_ABI(bytecode.size() > 5);
    CHECK_ABI(static_cast<unsigned char>(bytecode[0]) == 0x1Bu);
    CHECK_ABI(bytecode[1] == 'L' && bytecode[2] == 'J');

    CHECK_ABI(luaL_loadbuffer(vm.L, bytecode.data(), bytecode.size(), "=dumped_chunk") == 0);
    CHECK_ABI(lua_pcall(vm.L, 0, 1, 0) == 0);
    REQUIRE_EQ(std::string(lua_tostring(vm.L, -1)), std::string("60:kestrel"));
    lua_pop(vm.L, 1);
    CHECK_ABI(lua_gettop(vm.L) == 0);
    return true;
}

bool testAmf3NativeModuleRoundTripAndFuzzGuards() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);
    luaopen_amf3_extensions(vm.L);
    lua_settop(vm.L, 0);

    const char* amfScript = R"LUA(
        local amf3 = require("amf3")
        local payload = {
            cmd = "battle.enter",
            seq = 123456,
            big_int = 268435455,
            neg_int = -268435456,
            ratio = 3.141592653589793,
            flags = { true, false, "repeat_str", "repeat_str" },
            sparse = {
                [1] = "first",
                [-5] = "negative_key",
                [1.5] = "fractional_key",
                [1e20] = "astronomic_key",
            }
        }
        local blob, encErr = amf3.encode(payload)
        assert(type(blob) == "string" and #blob > 16, tostring(encErr))
        local decoded, nextPos = amf3.decode(blob)
        assert(type(decoded) == "table", tostring(nextPos))
        assert(decoded.cmd == "battle.enter")
        assert(decoded.seq == 123456)
        assert(decoded.big_int == 268435455)
        assert(decoded.neg_int == -268435456)
        assert(math.abs(decoded.ratio - 3.141592653589793) < 1e-12)
        assert(decoded.flags[1] == true and decoded.flags[2] == false)
        assert(decoded.flags[3] == "repeat_str" and decoded.flags[4] == "repeat_str")
        assert(decoded.sparse["-5"] == "negative_key")

        local forgedBomb = string.char(0x09, 0xFF, 0xFF, 0xFF, 0xFF, 0x01)
        local okBomb, bombErr = pcall(amf3.decode, forgedBomb)
        assert(not okBomb and type(bombErr) == "string" and string.find(bombErr, "truncated", 1, true), tostring(bombErr))

        local okTrunc, truncErr = pcall(amf3.decode, string.char(0x05, 0x40, 0x09, 0x21))
        assert(not okTrunc and type(truncErr) == "string", tostring(truncErr))

        return "amf3_verified"
    )LUA";
    return vm.evalExpectString(amfScript, "amf3_verified", "AMF3 Lua Error");
}

bool testLua226CompatShimRuntimeBridges() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* mockAxScript = R"LUA(
        ax = {
            Node = { setLocalZOrder = function(s, z) s._z = z end, getLocalZOrder = function(s) return s._z end },
            Layer = {},
            Sequence = { create = function(cls, ...) return { actions = {...} } end },
            Spawn    = { create = function(cls, ...) return { actions = {...} } end },
            Label    = {
                create = function() return { kind = "empty" } end,
                createWithBMFont = function(cls, fnt, str) return { kind = "bmf", fnt = fnt, str = str } end,
                createWithSystemFont = function(cls, str, fnt, sz) return { kind = "sys", str = str, fnt = fnt, sz = sz } end,
            },
        }
        axui = {
            Widget = { addTouchEventListener = function(self, cb) self._cb = cb end },
            Text   = { setString = function(self, s) self._s = s end, getString = function(self) return self._s end },
        }
        tolua = {
            cast = function(obj, typeName) return { casted = obj, targetType = typeName } end
        }
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, mockAxScript) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyShimScript = R"LUA(
        assert(type(module) == "function" and type(package.seeall) == "function")
        assert(type(string.gfind) == "function")

        local p = ccp(12, 34)
        local q = ccpAdd(p, CCPoint(8, 6))
        assert(q.x == 20 and q.y == 40)
        local sz = CCSizeMake(1136, 640)
        assert(sz.width == 1136 and sz.height == 640)
        local rc = CCRectMake(10, 10, 100, 50)
        assert(CCRectContainsPoint(rc, ccp(50, 30)) == true)
        assert(CCRectContainsPoint(rc, ccp(5, 30)) == false)
        local col = ccc4(255, 128, 64, 200)
        assert(col.r == 255 and col.g == 128 and col.b == 64 and col.a == 200)

        assert(ax.Handler.EVENT_TOUCH_BEGAN == 40)
        assert(ax.Handler.EVENT_SPINE_ANIMATION_COMPLETE == 66)

        local bmf = CCLabelBMFont:create("999", "res/fonts/dmg.fnt")
        assert(bmf.kind == "bmf" and bmf.fnt == "res/fonts/dmg.fnt" and bmf.str == "999")

        local seq = CCSequence:create({ "act1", "act2", "act3" })
        assert(#seq.actions == 3 and seq.actions[2] == "act2")

        local hit = 0
        local target = {}
        CCNotificationCenter:sharedNotificationCenter():registerScriptObserver(
            target, function(name) if name == "EVT_WIN" then hit = hit + 1 end end, "EVT_WIN")
        CCNotificationCenter:sharedNotificationCenter():postNotification("EVT_WIN")
        CCNotificationCenter:sharedNotificationCenter():unregisterScriptObserver(target, "EVT_WIN")
        CCNotificationCenter:sharedNotificationCenter():postNotification("EVT_WIN")
        assert(hit == 1)

        local w = setmetatable({}, { __index = axui.Widget })
        local gotTarget, gotEvent = nil, nil
        local uiOwner = { id = 77 }
        w:addTouchEventListener(uiOwner, function(self, sender, ev)
            gotTarget = self.id
            gotEvent  = ev
        end)
        w._cb(w, TOUCH_EVENT_ENDED)
        assert(gotTarget == 77 and gotEvent == 2)

        return "shim_verified"
    )LUA";
    return vm.evalExpectString(verifyShimScript, "shim_verified", "Shim Lua Error");
}

bool testLua226CompatShimStrokeAndRichText() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupMocks = R"LUA(
        local lastOutline, lastShadow = nil, nil
        local titleRenderer = {
            enableOutline = function(_, col, sz) lastOutline = { col = col, sz = sz } end,
            disableEffect = function() lastOutline = "disabled" end,
        }
        ax = {
            Label = {
                create = function() return {} end,
                enableOutline = function(_, col, sz) lastOutline = { col = col, sz = sz } end,
                disableEffect = function() lastOutline = "disabled" end,
                enableShadow = function(_, col, off, blur) lastShadow = { col = col, off = off, blur = blur } end,
            },
        }
        axui = {
            Text = { enableOutline = ax.Label.enableOutline, disableEffect = ax.Label.disableEffect, enableShadow = ax.Label.enableShadow },
            Button = { getTitleRenderer = function() return titleRenderer end },
            RichText = { create = function() return { kind = "RichText" } end },
            RichElementText = { create = function() return { kind = "RichElementText" } end },
            RichElementCustomNode = { create = function() return { kind = "RichElementCustomNode" } end },
        }
        _G.__getLastOutline = function() return lastOutline end
        _G.__getLastShadow  = function() return lastShadow end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupMocks) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyScript = R"LUA(
        assert(RichText == axui.RichText, "RichText global alias missing")
        assert(RichElementText == axui.RichElementText, "RichElementText global alias missing")
        assert(RichElementCustomNode == axui.RichElementCustomNode, "RichElementCustomNode global alias missing")

        ax.Label:enableStroke(ccc3(0x82, 0x24, 0x0f), 2, true)
        local o1 = __getLastOutline()
        assert(o1 and o1.col.r == 0x82 and o1.col.g == 0x24 and o1.col.b == 0x0f and o1.col.a == 255 and o1.sz == 2)

        axui.Button:enableTitleStroke(ccc3(0x5c, 0x33, 0x20), 1, true)
        local o2 = __getLastOutline()
        assert(o2 and o2.col.r == 0x5c and o2.col.g == 0x33 and o2.col.b == 0x20 and o2.sz == 1)

        ax.Label:enableShadow(CCSize(2, -2), 0.5, 3, true)
        local sh = __getLastShadow()
        assert(sh and sh.col.a == 128 and sh.off.x == 2 and sh.off.y == -2 and sh.blur == 3)
        return "stroke_and_richtext_verified"
    )LUA";
    return vm.evalExpectString(verifyScript, "stroke_and_richtext_verified", "Stroke/RichText Shim Lua Error");
}

bool testLua226CompatShimToluaIsClassAndSafeWidgetCast() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupIsClassEnv = R"LUA(
        local reg = {}
        local supers = {}
        local udMeta = {}

        local function registerSuper(sub, sup)
            supers[sub] = supers[sub] or {}
            supers[sub][sup] = true
            if supers[sup] then
                for k, v in pairs(supers[sup]) do supers[sub][k] = v end
            end
        end

        local function makeIsClass(typeName, baseTypeName, methods)
            local mt = methods or {}
            mt.__tolua_type = typeName
            local baseMt = baseTypeName and reg[baseTypeName] or nil
            if baseMt then
                registerSuper(typeName, baseTypeName)
                setmetatable(mt, {
                    __index = function(_, k) return baseMt[k] end
                })
            end
            mt.__index = function(obj, k)
                if type(obj) == "userdata" then
                    local cur = udMeta[obj]
                    while cur do
                        local v = rawget(cur, k)
                        if v ~= nil then return v end
                        cur = cur.__base_mt
                    end
                    return nil
                end
                local v = rawget(mt, k)
                if v ~= nil then return v end
                return baseMt and rawget(baseMt, k) or nil
            end
            mt.__base_mt = baseMt
            reg[typeName] = mt

            local cls = { [".isclass"] = true }
            setmetatable(cls, mt)
            rawset(mt, "create", rawget(mt, "create") or function()
                local u = newproxy(true)
                local um = getmetatable(u)
                udMeta[u] = mt
                um.__index = mt.__index
                return u
            end)
            return cls
        end

        tolua = {
            type = function(o)
                if type(o) == "userdata" and udMeta[o] then return udMeta[o].__tolua_type end
                return type(o)
            end,
            cast = function(o, targetType)
                if type(o) ~= "userdata" then return o end
                local curType = udMeta[o] and udMeta[o].__tolua_type
                local targetMt = reg[targetType]
                -- Exact reproduction of Axmol tolua_bnd_cast (tolua_map.c:412 + tolua_push.c:25):
                -- when targetMt is absent from LUA_REGISTRYINDEX, tolua_pushusertype pushes nothing
                -- and tolua_bnd_cast returns arg 2 (the targetType string itself)!
                if not targetMt then return targetType end
                if curType and supers[curType] and supers[curType][targetType] then
                    return o
                end
                udMeta[o] = targetMt
                return o
            end,
        }

        local lastOutline, lastState, lastSize, lastTouch = nil, nil, nil, nil
        local titleR = { enableOutline = function(_, c, s) lastOutline = { c = c, s = s } end }
        local s9Virt = { setState = function(_, st) lastState = st end }

        ax = {
            Object = makeIsClass("ax.Object", nil, {}),
        }
        ax.Node = makeIsClass("ax.Node", "ax.Object", {
            setContentSize = function(_, a, b) lastSize = { a = a, b = b } end,
            getContentSize = function() return { width = 88, height = 44 } end,
        })
        ax.Sprite = makeIsClass("ax.Sprite", "ax.Node", {
            getDescription = function() return "Sprite" end,
        })
        ax.SpriteFrameCache = makeIsClass("ax.SpriteFrameCache", "ax.Object", {
            getSpriteFrameByName = function(_, name) return "frame:" .. tostring(name) end,
        })
        ax.SpriteFrameCache.getInstance = function() return ax.SpriteFrameCache:create() end

        axui = {}
        axui.Widget = makeIsClass("axui.Widget", "ax.Node", {
            addTouchEventListener = function(self, cb) lastTouch = cb end,
            getVirtualRenderer = function() return s9Virt end,
        })
        axui.Button = makeIsClass("axui.Button", "axui.Widget", {
            getTitleRenderer = function() return titleR end,
        })

        ccs = {}
        ccs.Armature = makeIsClass("ccs.Armature", "ax.Node", {
            getDescription = function() return "Armature" end,
        })
        ccs.Bone = makeIsClass("ccs.Bone", "ax.Node", {
            getDescription = function() return "<Node | Tag = -1" end,
        })

        _G.__getTestState = function()
            return { outline = lastOutline, state = lastState, size = lastSize, touch = lastTouch }
        end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupIsClassEnv) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyIsClass = R"LUA(
        local bone = ccs.Bone:create()
        assert(tolua.type(bone) == "ccs.Bone", "expected ccs.Bone")
        assert(type(bone.setShaderWithVertexShaderByteArray) == "function",
               "userdata ccs.Bone did not inherit setShaderWithVertexShaderByteArray from ax.Node metatable")
        assert(bone:setShaderWithVertexShaderByteArray("vsh", "0.299") == bone)

        local afterWidgetCast = tolua.cast(bone, "Widget")
        assert(tolua.type(afterWidgetCast) == "ccs.Bone",
               "tolua.cast(bone, 'Widget') corrupted metatable to: " .. tostring(tolua.type(afterWidgetCast)))
        local afterDescCast = tolua.cast(afterWidgetCast, afterWidgetCast:getDescription())
        assert(type(afterDescCast) == "userdata" and tolua.type(afterDescCast) == "ccs.Bone",
               "tolua.cast(bone, '<Node | Tag = -1') returned non-Bone: " .. type(afterDescCast) .. " / " .. tostring(tolua.type(afterDescCast)))
        local afterUnkCast = tolua.cast(afterDescCast, "UnregisteredLegacyClass")
        assert(type(afterUnkCast) == "userdata" and tolua.type(afterUnkCast) == "ccs.Bone",
               "tolua.cast(bone, 'UnregisteredLegacyClass') returned non-userdata: " .. type(afterUnkCast))

        local btn = axui.Button:create()
        btn:setShaderWithVertexShaderByteArray("vsh", "0.299")
        btn:enableTitleStroke(ccc3(11, 22, 33), 3)
        btn:setSize(CCSize(200, 60))
        local clicked = 0
        btn:addTouchEventListener({ tag = 9 }, function(owner, _sender, ev)
            if owner.tag == 9 and ev == TOUCH_EVENT_ENDED then clicked = clicked + 1 end
        end)
        local st = __getTestState()
        assert(st.state == 1, "expected Scale9 gray state=1")
        assert(st.outline and st.outline.c.r == 11 and st.outline.s == 3, "Button userdata enableTitleStroke failed")
        assert(st.size and st.size.a.width == 200, "Button userdata setSize failed")
        assert(type(st.touch) == "function", "Button userdata addTouchEventListener wrapper missing")
        st.touch(btn, TOUCH_EVENT_ENDED)
        assert(clicked == 1, "Button 2-arg touch callback did not fire")

        local rawObjUd = ax.Object:create()
        assert(type(rawObjUd.setShaderWithVertexShaderByteArray) == "function",
               "ax.Object root metatable missing setShaderWithVertexShaderByteArray fallback")
        assert(rawObjUd:setShaderWithVertexShaderByteArray("vsh", "0.299") == rawObjUd)

        local sfc = CCSpriteFrameCache:sharedSpriteFrameCache()
        assert(sfc:spriteFrameByName("login_bg.png") == "frame:login_bg.png")

        return "isclass_and_cast_verified"
    )LUA";
    CHECK_ABI(vm.evalExpectString(verifyIsClass, "isclass_and_cast_verified", "Tolua .isclass / cast Shim Error"));

    // Simulate C++ AutoreleasePool freeing an un-retained Widget userdata (setting *ubox = nullptr):
    // tolua.isnull(deadUd) MUST be true and tolua.cast(deadUd, "Widget") MUST return nil (JsonUiCache.lua:23).
    void** ubox = static_cast<void**>(lua_newuserdata(vm.L, sizeof(void*)));
    int dummyAlive = 42;
    *ubox = &dummyAlive;
    lua_setglobal(vm.L, "__test_cached_widget_ud");
    CHECK_ABI(luaL_dostring(vm.L, R"LUA(
        assert(tolua.isnull(__test_cached_widget_ud) == false, "live ubox must not be isnull")
        assert(tolua.cast(__test_cached_widget_ud, "Widget") ~= nil, "live ubox cast must be non-nil")
    )LUA") == 0);
    *ubox = nullptr;
    CHECK_ABI(luaL_dostring(vm.L, R"LUA(
        assert(tolua.isnull(__test_cached_widget_ud) == true, "expired ubox must be isnull")
        assert(tolua.cast(__test_cached_widget_ud, "Widget") == nil, "tolua.cast on expired ubox must return nil")
        assert(tolua.cast(__test_cached_widget_ud, "CCLayer") == nil, "tolua.cast(expired, CCLayer) must return nil")
    )LUA") == 0);
    return true;
}


bool testLua226CompatShimCleanupBoolForwarding() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupMocks = R"LUA(
        local log = {}
        ax = {
            Node = {
                removeFromParent = function(_, c) table.insert(log, {"node_rfp", c}) end,
                removeAllChildren = function(_, c) table.insert(log, {"node_rac", c}) end,
            },
        }
        axui = {
            Widget = {
                removeFromParent = function(_, c) table.insert(log, {"widget_rfp", c}) end,
                removeAllChildren = function(_, c) table.insert(log, {"widget_rac", c}) end,
            },
        }
        _G.__getCleanupLog = function() return log end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupMocks) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyCleanup = R"LUA(
        local n = setmetatable({}, { __index = ax.Node })
        n:removeFromParentAndCleanup(false)
        n:removeFromParentAndCleanup(true)
        n:removeFromParentAndCleanup()
        n:removeAllChildrenWithCleanup(false)
        n:removeAllChildrenWithCleanup()

        local w = setmetatable({}, { __index = axui.Widget })
        w:removeFromParentAndCleanup(false)
        w:removeAllChildrenWithCleanup(false)
        w:removeAllChildrenWithCleanup(true)

        local log = __getCleanupLog()
        assert(#log == 8, "expected 8 calls, got " .. tostring(#log))
        assert(log[1][1] == "node_rfp"   and log[1][2] == false)
        assert(log[2][1] == "node_rfp"   and log[2][2] == true)
        assert(log[3][1] == "node_rfp"   and log[3][2] == true)
        assert(log[4][1] == "node_rac"   and log[4][2] == false)
        assert(log[5][1] == "node_rac"   and log[5][2] == true)
        assert(log[6][1] == "widget_rfp" and log[6][2] == false)
        assert(log[7][1] == "widget_rac" and log[7][2] == false)
        assert(log[8][1] == "widget_rac" and log[8][2] == true)
        return "cleanup_forwarding_ok"
    )LUA";
    return vm.evalExpectString(verifyCleanup, "cleanup_forwarding_ok", "Cleanup Forwarding Error");
}

bool testLua226CompatShimSpriteBatchNodeAliasesAndOverloads() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupMocks = R"LUA(
        local reg = {}
        local udMeta = {}
        local ops = {}

        local function makeIsClass(typeName, baseTypeName, methods)
            local mt = methods or {}
            mt.__tolua_type = typeName
            local baseMt = baseTypeName and reg[baseTypeName] or nil
            mt.__base_mt = baseMt
            mt.__index = function(obj, k)
                if type(obj) == "userdata" then
                    local cur = udMeta[obj]
                    while cur do
                        local v = rawget(cur, k)
                        if v ~= nil then return v end
                        cur = cur.__base_mt
                    end
                    return nil
                end
                local v = rawget(mt, k)
                if v ~= nil then return v end
                return baseMt and rawget(baseMt, k) or nil
            end
            reg[typeName] = mt
            local cls = { [".isclass"] = true }
            setmetatable(cls, mt)
            rawset(mt, "create", rawget(mt, "create") or function()
                local u = newproxy(true)
                local um = getmetatable(u)
                udMeta[u] = mt
                um.__index = mt.__index
                return u
            end)
            return cls
        end

        tolua = {
            type = function(o)
                if type(o) == "userdata" and udMeta[o] then return udMeta[o].__tolua_type end
                return type(o)
            end,
            cast = function(o, targetType)
                if type(o) ~= "userdata" then return o end
                local targetMt = reg[targetType]
                if not targetMt then return targetType end
                udMeta[o] = targetMt
                return o
            end,
        }

        local function newProxyOf(typeName)
            local u = newproxy(true)
            local um = getmetatable(u)
            local mt = reg[typeName]
            udMeta[u] = mt
            um.__index = mt.__index
            return u
        end

        ax = {
            Object = makeIsClass("ax.Object", nil, {}),
        }
        ax.Node = makeIsClass("ax.Node", "ax.Object", {})
        ax.Sprite = makeIsClass("ax.Sprite", "ax.Node", {})
        ax.Texture2D = makeIsClass("ax.Texture2D", "ax.Object", {})
        ax.SpriteBatchNode = makeIsClass("ax.SpriteBatchNode", "ax.Node", {
            create = function(cls, fileImage, capacity)
                table.insert(ops, {"create", fileImage, capacity})
                return newProxyOf("ax.SpriteBatchNode")
            end,
            createWithTexture = function(cls, tex, capacity)
                table.insert(ops, {"createWithTexture", tex ~= nil, capacity})
                return newProxyOf("ax.SpriteBatchNode")
            end,
            new = function(cls)
                table.insert(ops, {"new"})
                return newProxyOf("ax.SpriteBatchNode")
            end,
            initWithTexture = function(self, tex, cap)
                table.insert(ops, {"initWithTexture", tex ~= nil, cap})
                return true
            end,
            initWithFile = function(self, fileImage, cap)
                table.insert(ops, {"initWithFile", fileImage, cap})
                return true
            end,
            addChild = function(self, child, z, tagOrName)
                table.insert(ops, {"addChild", child ~= nil, z, tagOrName})
                return self
            end,
            reorderChild = function(self, child, z)
                table.insert(ops, {"reorderChild", child ~= nil, z})
                return self
            end,
            removeChild = function(self, child, cleanup)
                table.insert(ops, {"removeChild", child ~= nil, cleanup})
                return self
            end,
            removeAllChildrenWithCleanup = function(self, cleanup)
                table.insert(ops, {"removeAllChildrenWithCleanup", cleanup})
                return self
            end,
            removeAllChildren = function(self, cleanup)
                table.insert(ops, {"removeAllChildren", cleanup})
                return self
            end,
            setTexture = function(self, tex)
                table.insert(ops, {"setTexture", tex ~= nil})
                return self
            end,
            getTextureAtlas = function(self)
                table.insert(ops, {"getTextureAtlas"})
                return nil
            end,
            setTextureAtlas = function(self, atlas)
                table.insert(ops, {"setTextureAtlas", atlas ~= nil})
                return self
            end,
        })
        ax.TextureCache = makeIsClass("ax.TextureCache", "ax.Object", {
            getTextureForKey = function(self, key)
                table.insert(ops, {"getTextureForKey", key})
                return nil
            end,
        })
        axui = {
            Widget = makeIsClass("axui.Widget", "ax.Node", {}),
            Scale9Sprite = makeIsClass("axui.Scale9Sprite", "ax.Node", {}),
        }
        _G.__getBatchOps = function() return ops end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupMocks) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyScript = R"LUA(
        assert(CCSpriteBatchNode == ax.SpriteBatchNode, "CCSpriteBatchNode must alias ax.SpriteBatchNode")

        local tex = ax.Texture2D:create()
        local b1 = CCSpriteBatchNode:create("gameImage/number/VIP.pvr.ccz")
        local b2 = CCSpriteBatchNode:createWithTexture(tex, 16)
        local b3 = CCSpriteBatchNode:new()
        assert(b1 ~= nil and b2 ~= nil and b3 ~= nil)

        local c1 = tolua.cast(b1, "CCSpriteBatchNode")
        local c2 = tolua.cast(b1, "ax.SpriteBatchNode")
        assert(type(c1) == "userdata" and tolua.type(c1) == "ax.SpriteBatchNode")
        assert(type(c2) == "userdata" and tolua.type(c2) == "ax.SpriteBatchNode")

        local s9 = axui.Scale9Sprite:create()
        local s9Cast = tolua.cast(s9, "CCSpriteBatchNode")
        assert(tolua.type(s9Cast) == "axui.Scale9Sprite", "Scale9Sprite must not be cast to SpriteBatchNode")

        local child = ax.Sprite:create()
        b1:addChild(child)
        b1:addChild(child, 5, 42)
        b1:addChild(child, 6, "digit_1")
        b1:reorderChild(child, 9)
        b1:removeChild(child, true)
        b1:removeAllChildrenWithCleanup(true)
        assert(b1:addChild(nil) == b1, "addChild(nil) must return self")
        assert(b1:addChild(b1) == b1, "addChild(self) must return self")
        assert(b1:removeChild(nil) == b1, "removeChild(nil) must return self")
        b1:removeAllChildrenWithCleanup()
        b1:removeAllChildren()
        b1:setTexture(nil)
        assert(b1:getTextureAtlas() == nil, "getTextureAtlas() must return nil")
        assert(b1:setTextureAtlas(nil) == b1, "setTextureAtlas(nil) must return self")

        local ops = __getBatchOps()
        assert(ops[1][1] == "create" and ops[1][2] == "gameImage/number/VIP.pvr.ccz")
        assert(ops[2][1] == "createWithTexture" and ops[2][2] == true and ops[2][3] == 16)
        assert(ops[3][1] == "new")
        assert(ops[4][1] == "addChild" and ops[4][2] == true)
        assert(ops[5][1] == "addChild" and ops[5][3] == 5 and ops[5][4] == 42)
        assert(ops[6][1] == "addChild" and ops[6][3] == 6 and ops[6][4] == "digit_1")
        assert(ops[7][1] == "reorderChild" and ops[7][3] == 9)
        assert(ops[8][1] == "removeChild" and ops[8][3] == true)
        assert(ops[9][1] == "removeAllChildrenWithCleanup" and ops[9][2] == true)
        assert(ops[10][1] == "addChild" and ops[10][2] == false)
        assert(ops[11][1] == "addChild" and ops[11][2] == true)
        assert(ops[12][1] == "removeChild" and ops[12][2] == false)
        assert(ops[13][1] == "removeAllChildrenWithCleanup" and ops[13][2] == nil)
        assert(ops[14][1] == "removeAllChildren" and ops[14][2] == nil)
        assert(ops[15][1] == "setTexture" and ops[15][2] == false)
        assert(ops[16][1] == "getTextureAtlas")
        assert(ops[17][1] == "setTextureAtlas" and ops[17][2] == false)

        assert(ax.TextureCache.textureForKey == ax.TextureCache.getTextureForKey)
        return "spritebatchnode_shim_verified"
    )LUA";
    return vm.evalExpectString(verifyScript, "spritebatchnode_shim_verified", "SpriteBatchNode Shim Error");
}

bool testLua226CompatShimSpriteFrameCacheAxmolAliases() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupMocks = R"LUA(
        local reg = {}
        local udMeta = {}
        local function makeIsClass(typeName, baseTypeName, methods)
            local mt = methods or {}
            mt.__tolua_type = typeName
            local baseMt = baseTypeName and reg[baseTypeName] or nil
            mt.__base_mt = baseMt
            mt.__index = function(obj, k)
                if type(obj) == "userdata" then
                    local cur = udMeta[obj]
                    while cur do
                        local v = rawget(cur, k)
                        if v ~= nil then return v end
                        cur = cur.__base_mt
                    end
                    return nil
                end
                local v = rawget(mt, k)
                if v ~= nil then return v end
                return baseMt and rawget(baseMt, k) or nil
            end
            reg[typeName] = mt
            local cls = { [".isclass"] = true }
            setmetatable(cls, mt)
            return cls
        end

        local function newProxyOf(typeName)
            local u = newproxy(true)
            local um = getmetatable(u)
            local mt = reg[typeName]
            udMeta[u] = mt
            um.__index = mt.__index
            return u
        end

        ax = { Object = makeIsClass("ax.Object", nil, {}) }
        -- Real Axmol v2.11.5 exposes getSpriteFrame on ax.SpriteFrameCache, NOT getSpriteFrameByName.
        ax.SpriteFrameCache = makeIsClass("ax.SpriteFrameCache", "ax.Object", {
            getSpriteFrame = function(self, name)
                if type(self) ~= "userdata" then error("expected userdata self") end
                return "frame:" .. tostring(name)
            end,
        })
        local singleton = newProxyOf("ax.SpriteFrameCache")
        ax.SpriteFrameCache.getInstance = function() return singleton end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupMocks) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyScript = R"LUA(
        local sfc = CCSpriteFrameCache:sharedSpriteFrameCache()
        assert(type(sfc) == "userdata")
        assert(type(sfc.getSpriteFrameByName) == "function", "instance missing getSpriteFrameByName")
        assert(type(sfc.spriteFrameByName) == "function", "instance missing spriteFrameByName")
        assert(sfc:getSpriteFrameByName("VIP0.png") == "frame:VIP0.png")
        assert(sfc:spriteFrameByName("VIP0.png") == "frame:VIP0.png")
        assert(ax.SpriteFrameCache:getSpriteFrameByName("battle0.png") == "frame:battle0.png")
        assert(ax.SpriteFrameCache:spriteFrameByName("zaixian0.png") == "frame:zaixian0.png")
        assert(rawget(ax.SpriteFrameCache, "getSpriteFrameByName") ~= nil)
        assert(rawget(ax.SpriteFrameCache, "spriteFrameByName") ~= nil)
        return "spriteframecache_aliases_verified"
    )LUA";
    return vm.evalExpectString(verifyScript, "spriteframecache_aliases_verified", "SpriteFrameCache Alias Shim Error");
}

bool testLua226CompatShimArmatureAnimationBindings() {
    ScopedLuaVm vm;
    CHECK_ABI(vm.L != nullptr);

    const char* setupMocks = R"LUA(
        local reg = {}
        local udMeta = {}
        local stateLog = {}
        local nativeStopped, nativePaused, nativeResumed = 0, 0, 0

        local function makeIsClass(typeName, baseTypeName, methods)
            local mt = methods or {}
            mt.__tolua_type = typeName
            local baseMt = baseTypeName and reg[baseTypeName] or nil
            mt.__base_mt = baseMt
            mt.__index = function(obj, k)
                if type(obj) == "userdata" then
                    local cur = udMeta[obj]
                    while cur do
                        local v = rawget(cur, k)
                        if v ~= nil then return v end
                        cur = cur.__base_mt
                    end
                    return nil
                end
                local v = rawget(mt, k)
                if v ~= nil then return v end
                return baseMt and rawget(baseMt, k) or nil
            end
            reg[typeName] = mt
            local cls = { [".isclass"] = true }
            setmetatable(cls, mt)
            rawset(mt, "create", rawget(mt, "create") or function()
                local u = newproxy(true)
                local um = getmetatable(u)
                udMeta[u] = mt
                um.__index = mt.__index
                return u
            end)
            return cls
        end

        tolua = {
            type = function(o)
                if type(o) == "userdata" and udMeta[o] then return udMeta[o].__tolua_type end
                return type(o)
            end,
            cast = function(o, targetType)
                if type(o) ~= "userdata" then return o end
                local targetMt = reg[targetType]
                if not targetMt then return targetType end
                udMeta[o] = targetMt
                return o
            end,
        }

        ax = { Object = makeIsClass("ax.Object", nil, {}) }
        ax.Node = makeIsClass("ax.Node", "ax.Object", {})
        ccs = {}
        ccs.ArmatureAnimation = makeIsClass("ccs.ArmatureAnimation", "ax.Object", {
            play = function(self, name) table.insert(stateLog, "play:" .. tostring(name)) end,
            getCurrentMovementID = function() return "idle" end,
            gotoAndPause = function(self, frame) table.insert(stateLog, "gotoAndPause:" .. tostring(frame)) end,
            -- Exact contract of native kArmAnimHooks {stop, pause, resume} registered in LuaHelpers.cpp:
            stop = function(self)
                if type(self) == "userdata" and not tolua.isnull(self) then
                    nativeStopped = nativeStopped + 1
                    table.insert(stateLog, "native_stop")
                end
            end,
            pause = function(self)
                if type(self) == "userdata" and not tolua.isnull(self) then
                    nativePaused = nativePaused + 1
                    table.insert(stateLog, "native_pause")
                end
            end,
            resume = function(self)
                if type(self) == "userdata" and not tolua.isnull(self) then
                    nativeResumed = nativeResumed + 1
                    table.insert(stateLog, "native_resume")
                end
            end,
        })
        _G.__getAnimState = function()
            return stateLog, nativeStopped, nativePaused, nativeResumed
        end
    )LUA";
    CHECK_ABI(luaL_dostring(vm.L, setupMocks) == 0);
    CHECK_ABI(gclient::compat::InstallLua226CompatShim(vm.L));

    const char* verifyScript = R"LUA(
        assert(CCArmatureAnimation == ccs.ArmatureAnimation, "CCArmatureAnimation alias missing")
        assert(type(ccs.ArmatureAnimation.stop) == "function", "missing stop")
        assert(type(ccs.ArmatureAnimation.pause) == "function", "missing pause")
        assert(type(ccs.ArmatureAnimation.resume) == "function", "missing resume")

        local anim = ccs.ArmatureAnimation:create()
        assert(type(anim.stop) == "function")
        assert(type(anim.pause) == "function")
        assert(type(anim.resume) == "function")

        anim:pause()
        anim:resume()
        anim:stop()

        -- Safe null / invalid self handling (must not error)
        assert(pcall(ccs.ArmatureAnimation.stop, nil))
        assert(pcall(ccs.ArmatureAnimation.pause, {}))
        assert(pcall(ccs.ArmatureAnimation.resume, "invalid"))

        local log, nStop, nPause, nResume = __getAnimState()
        assert(nPause == 1 and nResume == 1 and nStop == 1,
               "native ArmatureAnimation hooks overwritten or skipped")
        assert(#log == 3 and log[1] == "native_pause" and log[2] == "native_resume" and log[3] == "native_stop",
               "unexpected call log")
        return "armature_animation_bindings_verified"
    )LUA";
    return vm.evalExpectString(verifyScript, "armature_animation_bindings_verified", "ArmatureAnimation Bindings Error");
}

bool testWin32InProcessCrtHygiene() {
#ifdef _WIN32
    HMODULE hLua = ::GetModuleHandleW(L"lua51.dll");
    CHECK_ABI(hLua != nullptr);
    CHECK_ABI(::GetProcAddress(hLua, "luaL_newstate") != nullptr);
    CHECK_ABI(::GetProcAddress(hLua, "luaJIT_setmode") != nullptr);

    const wchar_t* forbiddenModules[] = {
        L"MSVCR100.dll", L"MSVCP100.dll",
        L"MSVCR110.dll", L"MSVCP110.dll",
        L"MSVCR120.dll", L"MSVCP120.dll",
        L"pthreadVCE2.dll",
#ifdef NDEBUG
        L"vcruntime140d.dll", L"msvcp140d.dll", L"ucrtbased.dll",
#endif
    };
    for (const wchar_t* modName : forbiddenModules) {
        if (::GetModuleHandleW(modName) != nullptr) {
            std::fwprintf(stderr, L"[CRT-VIOLATION] Forbidden DLL loaded in process: %ls\n", modName);
            return false;
        }
    }
#endif
    return true;
}

} // namespace

int main() {
    gclient::test::TestSuite suite("Kestrel Canvas LuaJIT 2.1 x64 ABI, Shim & Native AMF3 Test Suite");
    suite.run("01_LuaJIT_VmBoot_JitModeOn_And_HotLoopStackDiscipline", testLuaJitVmBootJitModeAndStackAbi);
    suite.run("02_LuaJIT_ErrorUnwindAcrossCBoundary_And_BytecodeRoundTrip", testLuaJitErrorUnwindAndBytecodeRoundTrip);
    suite.run("03_Amf3NativeModule_SparseFloatKeys_And_MalformedOomGuard", testAmf3NativeModuleRoundTripAndFuzzGuards);
    suite.run("04_Lua226CompatShim_Geometry_Handler_BMFont_And_WidgetCallbacks", testLua226CompatShimRuntimeBridges);
    suite.run("04b_Lua226CompatShim_Stroke_TitleStroke_Shadow_And_RichTextAliases", testLua226CompatShimStrokeAndRichText);
    suite.run("04c_Lua226CompatShim_ToluaIsClassMetatable_And_SafeWidgetCast", testLua226CompatShimToluaIsClassAndSafeWidgetCast);
    suite.run("04d_Lua226CompatShim_CleanupBoolForwarding_NodeAndWidget", testLua226CompatShimCleanupBoolForwarding);
    suite.run("04e_Lua226CompatShim_SpriteBatchNode_Aliases_And_Overloads", testLua226CompatShimSpriteBatchNodeAliasesAndOverloads);
    suite.run("04f_Lua226CompatShim_SpriteFrameCache_AxmolGetSpriteFrameAliases", testLua226CompatShimSpriteFrameCacheAxmolAliases);
    suite.run("04g_Lua226CompatShim_ArmatureAnimation_StopPauseResume", testLua226CompatShimArmatureAnimationBindings);
    suite.run("05_Win32InProcess_Lua51Exports_And_ZeroLegacyCrtHygiene", testWin32InProcessCrtHygiene);
    return suite.finishWithBanner();
}
