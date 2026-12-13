#include <jni.h>
#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "lua.h"
#include "lualib.h"
#include "Luau/Compiler.h"

// PocketStudio native Luau runner.
//
// Kotlin: LuauRuntime.run(source: ByteArray, name: String, timeoutMs: Int): ByteArray
// Returns records separated by 0x1E. Each record is one kind character followed by text:
//   'o' = print, 'w' = warn, 'e' = error, 'i' = info.
// Each run has its own lua_State and context, so several runs can happen at once.

namespace {

using Clock = std::chrono::steady_clock;

struct Ctx {
    std::vector<std::pair<char, std::string>> entries;
    size_t bytes = 0;
    bool truncated = false;
    Clock::time_point deadline;
};

Ctx* ctxOf(lua_State* L) { return static_cast<Ctx*>(lua_callbacks(L)->userdata); }

void emit(Ctx* c, char kind, const std::string& text) {
    if (!c) return;
    if (c->bytes > 262144) {
        if (!c->truncated) {
            c->truncated = true;
            c->entries.emplace_back('w', "Output limit reached - further output dropped.");
        }
        return;
    }
    c->bytes += text.size();
    c->entries.emplace_back(kind, text);
}

std::string joinArgs(lua_State* L) {
    const int count = lua_gettop(L);
    std::string out;
    for (int i = 1; i <= count; ++i) {
        if (i > 1) out += '\t';
        size_t length = 0;
        const char* value = luaL_tolstring(L, i, &length);
        if (value) out.append(value, length);
        lua_pop(L, 1);
    }
    return out;
}

int pocketPrint(lua_State* L) { emit(ctxOf(L), 'o', joinArgs(L)); return 0; }
int pocketWarn(lua_State* L) { emit(ctxOf(L), 'w', joinArgs(L)); return 0; }

// wait / task.wait: really sleeps (never past the script's time limit) and returns the time asked for.
int pocketWait(lua_State* L) {
    double seconds = luaL_optnumber(L, 1, 0.03);
    if (seconds < 0.001) seconds = 0.001;
    Ctx* c = ctxOf(L);
    auto want = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    if (c) {
        auto remain = c->deadline - Clock::now();
        if (remain < Clock::duration::zero()) remain = Clock::duration::zero();
        want = std::min(want, remain);
    }
    std::this_thread::sleep_for(want);
    lua_pushnumber(L, seconds);
    return 1;
}

// task.spawn / spawn: runs the function right away (no scheduler yet); errors are reported, not thrown.
int pocketSpawn(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    const int extra = lua_gettop(L) - 1;
    lua_pushvalue(L, 1);
    for (int i = 0; i < extra; ++i) lua_pushvalue(L, 2 + i);
    if (lua_pcall(L, extra, 0, 0) != 0) {
        const char* message = lua_tostring(L, -1);
        emit(ctxOf(L), 'e', message ? message : "error in spawned function");
        lua_pop(L, 1);
    }
    return 0;
}

int pocketTick(lua_State* L) {
    using namespace std::chrono;
    lua_pushnumber(L, duration<double>(system_clock::now().time_since_epoch()).count());
    return 1;
}

void onInterrupt(lua_State* L, int gc) {
    if (gc >= 0) return;  // only act on normal interrupts, not GC steps
    Ctx* c = ctxOf(L);
    if (c && Clock::now() > c->deadline) luaL_error(L, "Script timed out (possible infinite loop)");
}


// Explicit JS-runtime RPC queue. Payload is JSON and is validated again by LuauRpcHost.
int pocketStudioRpc(lua_State* L) {
    Ctx* c = ctxOf(L);
    luaL_checktype(L, 1, LUA_TSTRING);
    size_t length = 0;
    const char* json = lua_tolstring(L, 1, &length);
    if (!json || length == 0 || length > 16384) { luaL_error(L, "PocketStudio.rpc expects 1-16384 bytes of JSON"); return 0; }
    std::string value(json, length);
    if (value.find_first_of("\r\n") != std::string::npos) { luaL_error(L, "RPC JSON must be a single line"); return 0; }
    if (c) emit(c, 'r', value);
    return 0;
}

void registerGlobals(lua_State* L, const std::string& contextJson = "{}") {
    lua_pushcfunction(L, pocketPrint, "print");
    lua_setglobal(L, "print");
    lua_pushcfunction(L, pocketWarn, "warn");
    lua_setglobal(L, "warn");
    lua_pushcfunction(L, pocketWait, "wait");
    lua_setglobal(L, "wait");
    lua_pushcfunction(L, pocketSpawn, "spawn");
    lua_setglobal(L, "spawn");
    lua_pushcfunction(L, pocketTick, "tick");
    lua_setglobal(L, "tick");

    lua_newtable(L);
    lua_pushcfunction(L, pocketWait, "task.wait");
    lua_setfield(L, -2, "wait");
    lua_pushcfunction(L, pocketSpawn, "task.spawn");
    lua_setfield(L, -2, "spawn");
    lua_setglobal(L, "task");

    lua_newtable(L);
    lua_pushcfunction(L, pocketStudioRpc, "PocketStudio.rpc");
    lua_setfield(L, -2, "rpc");
    lua_setglobal(L, "PocketStudio");

    // Snapshot data supplied by the JavaScript runtime bridge. This is deliberately
    // a string, not a fake live Roblox object model.
    lua_pushlstring(L, contextJson.data(), contextJson.size());
    lua_setglobal(L, "PocketStudioContextJson");
}

std::string runScript(const std::string& code, const std::string& name, int timeoutMs, const std::string& contextJson = "{}") {
    Ctx ctx;
    ctx.deadline = Clock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 8000);

    lua_State* L = luaL_newstate();
    if (!L) return std::string("e") + "Luau: could not create a VM state.";

    lua_callbacks(L)->userdata = &ctx;
    lua_callbacks(L)->interrupt = onInterrupt;

    luaL_openlibs(L);
    registerGlobals(L, contextJson);
    luaL_sandbox(L);                       // read-only standard library
    lua_State* T = lua_newthread(L);       // the script runs on its own sandboxed thread
    luaL_sandboxthread(T);

    Luau::CompileOptions options;
    options.optimizationLevel = 1;
    options.debugLevel = 1;
    const std::string bytecode = Luau::compile(code, options);
    const std::string chunk = "=" + (name.empty() ? std::string("Script") : name);

    if (luau_load(T, chunk.c_str(), bytecode.data(), bytecode.size(), 0) != 0) {
        const char* message = lua_tostring(T, -1);
        emit(&ctx, 'e', message ? message : "unknown Luau compile error");
    } else if (lua_pcall(T, 0, 0, 0) != 0) {
        const char* message = lua_tostring(T, -1);
        emit(&ctx, 'e', message ? message : "unknown Luau runtime error");
    }
    lua_close(L);

    std::string payload;
    for (size_t i = 0; i < ctx.entries.size(); ++i) {
        if (i) payload += '\x1e';
        payload += ctx.entries[i].first;
        for (char ch : ctx.entries[i].second) payload += (ch == '\x1e') ? ' ' : ch;
    }
    return payload;
}

}  // namespace

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_pocket_studio_LuauRuntime_run(JNIEnv* env, jobject /* instance */, jbyteArray source, jstring name, jint timeoutMs) {
    std::string code;
    if (source) {
        const jsize length = env->GetArrayLength(source);
        code.resize(static_cast<size_t>(length));
        if (length > 0) env->GetByteArrayRegion(source, 0, length, reinterpret_cast<jbyte*>(&code[0]));
    }
    std::string chunk = "Script";
    if (name) {
        const char* chars = env->GetStringUTFChars(name, nullptr);
        if (chars) { chunk = chars; env->ReleaseStringUTFChars(name, chars); }
    }
    const std::string payload = runScript(code, chunk, static_cast<int>(timeoutMs));
    jbyteArray result = env->NewByteArray(static_cast<jsize>(payload.size()));
    if (result && !payload.empty()) env->SetByteArrayRegion(result, 0, static_cast<jsize>(payload.size()), reinterpret_cast<const jbyte*>(payload.data()));
    return result;
}


extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_pocket_studio_LuauRuntime_runWithContext(JNIEnv* env, jobject /* instance */, jbyteArray source, jstring name, jint timeoutMs, jstring contextJson) {
    std::string code;
    if (source) {
        const jsize length = env->GetArrayLength(source);
        code.resize(static_cast<size_t>(length));
        if (length > 0) env->GetByteArrayRegion(source, 0, length, reinterpret_cast<jbyte*>(&code[0]));
    }
    std::string chunk = "Script";
    if (name) { const char* chars = env->GetStringUTFChars(name, nullptr); if (chars) { chunk = chars; env->ReleaseStringUTFChars(name, chars); } }
    std::string context = "{}";
    if (contextJson) { const char* chars = env->GetStringUTFChars(contextJson, nullptr); if (chars) { context = chars; env->ReleaseStringUTFChars(contextJson, chars); } }
    const std::string payload = runScript(code, chunk, static_cast<int>(timeoutMs), context);
    jbyteArray result = env->NewByteArray(static_cast<jsize>(payload.size()));
    if (result && !payload.empty()) env->SetByteArrayRegion(result, 0, static_cast<jsize>(payload.size()), reinterpret_cast<const jbyte*>(payload.data()));
    return result;
}
