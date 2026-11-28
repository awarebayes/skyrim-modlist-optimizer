// SPDX-License-Identifier: GPL-3.0-or-later
// Links CommonLibSSE-NG (alandtse/CommonLibSSE-NG@7c27a75da3eb0db080c1f1f63f6df1b7cd733c2a, GPL-3.0-or-later).
// NspStartup: startup-time levers and phase markers for a large modlist. Every lever and marker group is a
// switch in NspStartup.ini; marks go to NspStartup.log in the SKSE log folder, one tab-separated line each:
// ms since process creation, epoch ms, thread id, event, detail.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <MinHook.h>
#include <Windows.h>
#include <d3d11.h>
#include <d3dcommon.h>
#include <winternl.h>
#include <psapi.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cwctype>
#include <condition_variable>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    using Msg = SKSE::MessagingInterface::Message;
    using Callback = void (*)(Msg*);

    // ---- clock and log -------------------------------------------------------------------------------

    double createEpochMs = 0.0;
    double baseEpochMs = 0.0;
    LARGE_INTEGER qpcFrequency{};
    LARGE_INTEGER qpcBase{};

    double FileTimeEpochMs(const FILETIME& time)
    {
        ULARGE_INTEGER value{};
        value.LowPart = time.dwLowDateTime;
        value.HighPart = time.dwHighDateTime;
        return static_cast<double>(value.QuadPart - 116444736000000000ULL) / 10000.0;
    }

    // Epoch time from the performance counter: the system clock alone ticks too coarsely for handler spans.
    double Now()
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return baseEpochMs + static_cast<double>(now.QuadPart - qpcBase.QuadPart) * 1000.0 / static_cast<double>(qpcFrequency.QuadPart);
    }

    std::mutex logMutex;
    std::FILE* logFile = nullptr;
    std::atomic<int> logLines{ 0 };
    constexpr int maxLogLines = 60000;

    void Mark(std::string_view event, std::string_view detail = {})
    {
        if (logLines.fetch_add(1, std::memory_order_relaxed) > maxLogLines) {
            return;
        }
        const double now = Now();
        std::lock_guard lock(logMutex);
        if (logFile) {
            std::fprintf(logFile, "%.1f\t%.1f\t%lu\t%.*s\t%.*s\n", now - createEpochMs, now, GetCurrentThreadId(),
                static_cast<int>(event.size()), event.data(), static_cast<int>(detail.size()), detail.data());
        }
    }

    void Flush()
    {
        std::lock_guard lock(logMutex);
        if (logFile) {
            std::fflush(logFile);
        }
    }

    // ---- settings ------------------------------------------------------------------------------------

    std::string Lower(std::string text)
    {
        for (auto& c : text) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return text;
    }

    std::vector<std::string> SplitList(const std::string& text)
    {
        std::vector<std::string> out;
        std::size_t at = 0;
        while (at <= text.size()) {
            const auto comma = std::min(text.find(',', at), text.size());
            auto item = text.substr(at, comma - at);
            while (!item.empty() && item.front() == ' ') {
                item.erase(item.begin());
            }
            while (!item.empty() && item.back() == ' ') {
                item.pop_back();
            }
            if (!item.empty()) {
                out.push_back(Lower(item));
            }
            at = comma + 1;
        }
        return out;
    }

    struct Settings
    {
        bool batchHooks = true;
        bool skipLoadSleep = true;
        std::vector<std::string> sleepModules{ "compassnavigationoverhaul.dll" };
        std::string codeSkips;
        bool shaderCache = true;
        std::wstring cacheDir;
        bool deferDataLoaded = true;
        std::vector<std::string> deferModules{ "wheeler.dll", "po3_photomode.dll" };
        std::string deferFrom;
        std::vector<std::string> deferMain;
        std::vector<std::string> deferParallel;
        std::vector<std::string> deferKeep{ "skyrimdevtools.dll" };
        bool messageTiming = true;
        bool fileMarks = true;
        bool engineMarks = true;
        int kidMode = 0;
        int largeRefMode = 1;
        int iniMode = 0;
        bool cwdCache = false;
        int attrMode = 0;
        bool loadSampler = false;
        bool formHash = false;
        int bsaBuffered = 0;
        int fileIndex = 0;
        int seek = 0;
        int cast = 0;
    };
    Settings settings;

    // A relative path would make the profile API search the Windows directory, so the ini is resolved against
    // the game's working directory, which is the Data root's parent under a mod manager's virtual tree.
    Settings ReadSettings()
    {
        const auto ini = (std::filesystem::current_path() / L"Data" / L"SKSE" / L"Plugins" / L"NspStartup.ini").wstring();
        auto flag = [&](const wchar_t* section, const wchar_t* key, bool fallback) {
            return GetPrivateProfileIntW(section, key, fallback ? 1 : 0, ini.c_str()) != 0;
        };
        auto text = [&](const wchar_t* section, const wchar_t* key, const wchar_t* fallback) {
            wchar_t buffer[2048]{};
            GetPrivateProfileStringW(section, key, fallback, buffer, static_cast<DWORD>(std::size(buffer)), ini.c_str());
            wchar_t expanded[2048]{};
            ExpandEnvironmentStringsW(buffer, expanded, static_cast<DWORD>(std::size(expanded)));
            return std::wstring(expanded);
        };
        auto narrow = [](const std::wstring& wide) { return std::filesystem::path(wide).string(); };
        Settings s;
        s.batchHooks = flag(L"Levers", L"bBatchHooks", true);
        s.skipLoadSleep = flag(L"Levers", L"bSkipLoadSleep", true);
        s.sleepModules = SplitList(narrow(text(L"Levers", L"sSleepModules", L"CompassNavigationOverhaul.dll")));
        s.codeSkips = narrow(text(L"Levers", L"sCodeSkips", L"CompassNavigationOverhaul.dll@68e00:4883EC28488BD1488D4C2438"));
        s.shaderCache = flag(L"Levers", L"bShaderCache", true);
        s.cacheDir = text(L"Levers", L"sShaderCacheDir", L"%LOCALAPPDATA%\\NspStartup\\shaders");
        s.deferDataLoaded = flag(L"Levers", L"bDeferDataLoaded", true);
        s.deferModules = SplitList(narrow(text(L"Levers", L"sDeferModules", L"wheeler.dll,po3_PhotoMode.dll")));
        {
            const auto from = SplitList(narrow(text(L"Levers", L"sDeferFrom", L"")));
            s.deferFrom = from.empty() ? std::string() : from.front();
        }
        s.deferKeep = SplitList(narrow(text(L"Levers", L"sDeferKeep", L"SkyrimDevTools.dll")));
        s.deferMain = SplitList(narrow(text(L"Levers", L"sDeferMain", L"")));
        s.deferParallel = SplitList(narrow(text(L"Levers", L"sDeferParallel", L"")));
        s.messageTiming = flag(L"Marks", L"bMessageTiming", true);
        s.fileMarks = flag(L"Marks", L"bFileMarks", true);
        s.engineMarks = flag(L"Marks", L"bEngineMarks", true);
        s.kidMode = static_cast<int>(GetPrivateProfileIntW(L"KidCache", L"iMode", 0, ini.c_str()));
        s.largeRefMode = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iLargeRefIndex", 1, ini.c_str()));
        s.iniMode = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iIniCache", 0, ini.c_str()));
        s.cwdCache = flag(L"Levers", L"bCwdCache", false);
        s.attrMode = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iAttrCache", 0, ini.c_str()));
        s.loadSampler = flag(L"Marks", L"bLoadSampler", false);
        s.formHash = flag(L"Marks", L"bFormStateHash", false);
        s.bsaBuffered = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iBsaBuffered", 0, ini.c_str()));
        s.fileIndex = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iFileArrayIndex", 0, ini.c_str()));
        s.seek = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iFilePositionCache", 0, ini.c_str()));
        s.cast = static_cast<int>(GetPrivateProfileIntW(L"Levers", L"iDynamicCastCache", 0, ini.c_str()));
        return s;
    }

    bool InList(const std::string& name, const std::vector<std::string>& list)
    {
        for (const auto& item : list) {
            if (item == name) {
                return true;
            }
        }
        return false;
    }

    // Lower-case file name of the module holding an address, and the address's offset in it.
    std::string ModuleOf(const void* address, std::uintptr_t* offset = nullptr)
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(address), &module)) {
            return "?";
        }
        if (offset) {
            *offset = reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module);
        }
        char name[MAX_PATH]{};
        GetModuleFileNameA(module, name, MAX_PATH);
        return Lower(std::filesystem::path(name).filename().string());
    }

    // Hooks are queued and enabled together by ApplyHooks: every enable freezes and resumes all threads, about
    // 45 ms each on a large modlist, so one batch costs one freeze instead of one per hook. bBatchHooks=0 enables
    // each hook as it is created.
    void ApplyHooks()
    {
        Mark("hooks applying");
        Flush();
        const auto applied = MH_ApplyQueued();
        Mark(applied == MH_OK ? "hooks applied" : "hooks apply failed", std::to_string(static_cast<int>(applied)));
    }

    template <class T>
    bool Hook(void* target, T* detour, T** original, const char* what)
    {
        if (!target) {
            Mark("hook missing", what);
            return false;
        }
        const auto created = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original));
        const auto enabled = created != MH_OK ? created : settings.batchHooks ? MH_QueueEnableHook(target) : MH_EnableHook(target);
        Mark(enabled == MH_OK ? "hook" : "hook failed", std::format("{} {}", what, static_cast<int>(enabled)));
        Flush();
        return enabled == MH_OK;
    }

    void* Export(const wchar_t* module, const char* name)
    {
        const auto handle = GetModuleHandleW(module);
        return handle ? reinterpret_cast<void*>(GetProcAddress(handle, name)) : nullptr;
    }

    // ---- bSkipLoadSleep / sCodeSkips: plugin-load sleeps -----------------------------------------------------------------
    // A plugin that sleeps inside SKSEPlugin_Load holds up every later plugin and the whole engine start. Every
    // sleep of 50 ms or more from any module before PostLoad is logged. Shortening the Sleep calls alone does not
    // help when the plugin sleeps through std::this_thread::sleep_for, whose loop re-checks the clock and spins
    // until the deadline, so the listed sleep_for call sites are made to return at once instead (see
    // CodeSkip below).

    std::atomic<bool> pluginLoading{ true };
    std::atomic<int> sleepsSkipped{ 0 };
    std::atomic<unsigned long long> sleepMsSkipped{ 0 };
    std::atomic<int> sleepLines{ 0 };
    using SleepFn = void(WINAPI*)(DWORD);
    using SleepExFn = DWORD(WINAPI*)(DWORD, BOOL);
    SleepFn originalSleep = nullptr;
    SleepExFn originalSleepEx = nullptr;

    DWORD FilterSleep(const void* caller, DWORD ms)
    {
        if (!pluginLoading.load(std::memory_order_relaxed) || ms == 0 || ms == INFINITE) {
            return ms;
        }
        std::uintptr_t offset = 0;
        const auto module = ModuleOf(caller, &offset);
        const bool skip = false;
        if ((skip || ms >= 50) && sleepLines.fetch_add(1) < 200) {
            Mark(skip ? "sleep skipped" : "sleep", std::format("{}+0x{:x}\t{}", module, offset, ms));
        }
        if (skip) {
            sleepsSkipped.fetch_add(1);
            sleepMsSkipped.fetch_add(ms);
            return 0;
        }
        return ms;
    }

    void WINAPI HookedSleep(DWORD ms)
    {
        originalSleep(FilterSleep(_ReturnAddress(), ms));
    }

    DWORD WINAPI HookedSleepEx(DWORD ms, BOOL alertable)
    {
        return originalSleepEx(FilterSleep(_ReturnAddress(), ms), alertable);
    }

    // A code skip names a function inside a plugin by module, offset and its first bytes. When that module is
    // mapped, and only if the bytes at the offset are exactly the expected ones (the same plugin build), the
    // function's first byte becomes a return. Used for a plugin whose load begins with a fixed sleep_for; the
    // file on disk is never changed.
    struct CodeSkip
    {
        std::string module;
        std::uintptr_t offset = 0;
        std::vector<std::uint8_t> expected;
        bool done = false;
    };
    std::vector<CodeSkip> codeSkips;

    std::vector<CodeSkip> ParseCodeSkips(const std::string& text)
    {
        std::vector<CodeSkip> out;
        for (const auto& item : SplitList(text)) {
            const auto at = item.find('@'), colon = item.find(':');
            if (at == std::string::npos || colon == std::string::npos || colon < at) {
                continue;
            }
            CodeSkip skip;
            skip.module = item.substr(0, at);
            skip.offset = std::stoull(item.substr(at + 1, colon - at - 1), nullptr, 16);
            const auto hex = item.substr(colon + 1);
            for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
                skip.expected.push_back(static_cast<std::uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
            }
            out.push_back(std::move(skip));
        }
        return out;
    }

    void ApplyCodeSkips(const std::string& module, std::uintptr_t base)
    {
        for (auto& skip : codeSkips) {
            if (skip.done || skip.module != module) {
                continue;
            }
            skip.done = true;
            auto* code = reinterpret_cast<std::uint8_t*>(base + skip.offset);
            if (std::memcmp(code, skip.expected.data(), skip.expected.size()) != 0) {
                Mark("code skip", std::format("{}+0x{:x}\tbytes differ, left alone", module, skip.offset));
                continue;
            }
            DWORD old = 0;
            if (VirtualProtect(code, 1, PAGE_EXECUTE_READWRITE, &old)) {
                code[0] = 0xC3;
                VirtualProtect(code, 1, old, &old);
                FlushInstructionCache(GetCurrentProcess(), code, 1);
                Mark("code skip", std::format("{}+0x{:x}\tapplied", module, skip.offset));
            }
        }
    }

    // ---- markers: plugin-load sampler ----------------------------------------------------------------
    // The external profiler attaches only after plugin loading, so a slow SKSEPlugin_Load shows only as a gap
    // between DLL loads. With bLoadSampler a thread samples the loading thread about every millisecond until
    // PostLoad. It stops the thread only to read its registers and copy the top of its stack, and classifies the
    // copy after resuming it: unwinding while the thread is stopped could wait on a lock that thread holds. Each
    // sample is charged to the plugin being loaded, by its innermost module (system DLLs by nearest export) and
    // its innermost frame inside a plugin. Return addresses come from scanning the copy for values that follow
    // a call instruction, so a stale one can occasionally count.

    struct LoadedModule
    {
        std::uintptr_t base;
        std::size_t size;
        std::string name;
        bool system;
        std::vector<std::pair<std::uint32_t, std::string>> exports;
        bool exportsRead = false;
    };
    std::mutex moduleMutex;
    std::vector<LoadedModule> loadedModules;
    std::string currentLoad = "(before first plugin)";
    std::thread samplerThread;
    std::atomic<bool> samplerStop{ false };
    std::map<std::string, std::map<std::string, int>> sampleLeaf, sampleFrame;
    std::map<std::string, int> sampleTotal;

    bool SystemModule(const std::string& name)
    {
        static const char* names[] = { "ntdll.dll", "kernelbase.dll", "kernel32.dll", "ucrtbase.dll", "msvcp140.dll", "vcruntime140.dll",
            "vcruntime140_1.dll", "usvfs_x64.dll", "skyrimse.exe", "win32u.dll", "user32.dll", "gdi32.dll",
            "gdi32full.dll", "advapi32.dll", "sechost.dll", "rpcrt4.dll", "combase.dll", "ole32.dll", "shell32.dll", "!!nspstartup.dll",
            "gameoverlayrenderer64.dll", "msvcrt.dll", "bcrypt.dll", "bcryptprimitives.dll", "crypt32.dll", "ws2_32.dll", "shlwapi.dll",
            "kernel.appcore.dll", "windows.storage.dll", "cfgmgr32.dll" };
        for (const auto* n : names) {
            if (name == n) {
                return true;
            }
        }
        return name.rfind("skse64_", 0) == 0;
    }

    void NoteModule(std::uintptr_t base, std::size_t size, const std::string& name)
    {
        std::lock_guard lock(moduleMutex);
        loadedModules.push_back({ base, size, name, SystemModule(name), {}, false });
    }

    LoadedModule* ModuleAtLocked(std::uintptr_t address)
    {
        for (auto& m : loadedModules) {
            if (address >= m.base && address < m.base + m.size) {
                return &m;
            }
        }
        return nullptr;
    }

    std::string ExportNear(LoadedModule& m, std::uintptr_t address)
    {
        if (!m.exportsRead) {
            m.exportsRead = true;
            const auto base = m.base;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (dir.VirtualAddress && dir.Size) {
                const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
                const auto* functions = reinterpret_cast<const std::uint32_t*>(base + ex->AddressOfFunctions);
                const auto* names = reinterpret_cast<const std::uint32_t*>(base + ex->AddressOfNames);
                const auto* ordinals = reinterpret_cast<const std::uint16_t*>(base + ex->AddressOfNameOrdinals);
                for (DWORD i = 0; i < ex->NumberOfNames; ++i) {
                    m.exports.emplace_back(functions[ordinals[i]], reinterpret_cast<const char*>(base + names[i]));
                }
                std::sort(m.exports.begin(), m.exports.end());
            }
        }
        const auto rva = static_cast<std::uint32_t>(address - m.base);
        auto it = std::upper_bound(m.exports.begin(), m.exports.end(), std::make_pair(rva, std::string("\xff")));
        if (it == m.exports.begin()) {
            return std::format("{}+0x{:x}", m.name, rva);
        }
        --it;
        return std::format("{}!{}", m.name, it->second);
    }

    // True when the bytes before `address` end in a call, so it is likely a return address.
    bool FollowsCall(std::uintptr_t address, const LoadedModule& m)
    {
        if (address < m.base + 8) {
            return false;
        }
        const auto* code = reinterpret_cast<const std::uint8_t*>(address);
        return code[-5] == 0xE8 || (code[-6] == 0xFF && (code[-5] & 0x38) == 0x10) || (code[-3] == 0xFF && (code[-2] & 0x38) == 0x10) ||
               (code[-2] == 0xFF && (code[-1] & 0x38) == 0x10) || (code[-7] == 0xFF && (code[-6] & 0x38) == 0x10);
    }

    void SamplerLoop(DWORD tid)
    {
        const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!thread || !timer) {
            Mark("load sampler", "could not open the loading thread or a timer");
            return;
        }
        {
            HMODULE modules[1024];
            DWORD needed = 0;
            if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
                for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < std::size(modules); ++i) {
                    MODULEINFO info{};
                    char name[MAX_PATH]{};
                    if (K32GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info)) &&
                        K32GetModuleBaseNameA(GetCurrentProcess(), modules[i], name, MAX_PATH)) {
                        NoteModule(reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll), info.SizeOfImage, Lower(name));
                    }
                }
            }
        }
        // The loading thread's stack bounds, from its TEB.
        struct ThreadBasic { NTSTATUS status; PVOID teb; CLIENT_ID id; ULONG_PTR affinity; LONG priority, basePriority; };
        using QueryThreadFn = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        const auto query = reinterpret_cast<QueryThreadFn>(Export(L"ntdll.dll", "NtQueryInformationThread"));
        ThreadBasic basic{};
        if (!query || query(thread, 0, &basic, sizeof(basic), nullptr) < 0 || !basic.teb) {
            Mark("load sampler", "no TEB");
            return;
        }
        const auto stackBase = reinterpret_cast<std::uintptr_t>(static_cast<NT_TIB*>(basic.teb)->StackBase);
        std::vector<std::uint64_t> copy(4096);
        std::uint64_t samples = 0;
        while (!samplerStop.load(std::memory_order_relaxed)) {
            LARGE_INTEGER due{};
            due.QuadPart = -10000;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 50);
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                break;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            std::size_t words = 0;
            if (GetThreadContext(thread, &context) && context.Rsp < stackBase) {
                words = std::min<std::size_t>(copy.size(), (stackBase - context.Rsp) / 8);
                std::memcpy(copy.data(), reinterpret_cast<const void*>(context.Rsp), words * 8);
            }
            ResumeThread(thread);
            if (!words) {
                continue;
            }
            ++samples;
            std::lock_guard lock(moduleMutex);
            auto* leaf = ModuleAtLocked(context.Rip);
            const auto leafName = !leaf ? std::string("?") : leaf->system ? ExportNear(*leaf, context.Rip) : leaf->name;
            std::string frame = leaf && !leaf->system ? std::format("{}+0x{:x}", leaf->name, context.Rip - leaf->base) : std::string();
            for (std::size_t i = 0; i < words && frame.empty(); ++i) {
                const auto* m = ModuleAtLocked(copy[i]);
                if (m && !m->system && FollowsCall(copy[i], *m)) {
                    frame = std::format("{}+0x{:x}", m->name, copy[i] - m->base);
                }
            }
            sampleTotal[currentLoad] += 1;
            sampleLeaf[currentLoad][leafName] += 1;
            sampleFrame[currentLoad][frame.empty() ? std::string("(no plugin frame)") : frame] += 1;
        }
        CloseHandle(timer);
        CloseHandle(thread);
        Mark("load sampler", std::format("{} samples", samples));
    }

    void StopLoadSampler()
    {
        if (!samplerThread.joinable()) {
            return;
        }
        samplerStop = true;
        samplerThread.join();
        std::vector<std::pair<int, std::string>> order;
        for (const auto& [name, n] : sampleTotal) {
            order.emplace_back(n, name);
        }
        std::sort(order.rbegin(), order.rend());
        auto top = [](const std::map<std::string, int>& counts) {
            std::vector<std::pair<int, std::string>> v;
            for (const auto& [k, n] : counts) {
                v.emplace_back(n, k);
            }
            std::sort(v.rbegin(), v.rend());
            std::string out;
            for (std::size_t i = 0; i < v.size() && i < 8; ++i) {
                out += std::format("{}{} {}", i ? "; " : "", v[i].second, v[i].first);
            }
            return out;
        };
        for (const auto& [n, name] : order) {
            if (n < 40) {
                break;
            }
            Mark("load sample", std::format("{}\t{}\tleaf: {}", name, n, top(sampleLeaf[name])));
            Mark("load sample", std::format("{}\t{}\tframe: {}", name, n, top(sampleFrame[name])));
        }
        Flush();
    }

    struct DllNotificationData
    {
        ULONG flags;
        const UNICODE_STRING* fullName;
        const UNICODE_STRING* baseName;
        void* base;
        ULONG size;
    };
    using DllNotificationFn = VOID(CALLBACK*)(ULONG, const DllNotificationData*, PVOID);
    using RegisterDllNotificationFn = LONG(NTAPI*)(ULONG, DllNotificationFn, PVOID, PVOID*);
    void* dllCookie = nullptr;

    VOID CALLBACK OnDllNotification(ULONG reason, const DllNotificationData* data, PVOID)
    {
        if (reason != 1 || !data || !data->baseName || !data->baseName->Buffer) {
            return;
        }
        std::wstring wide(data->baseName->Buffer, data->baseName->Length / sizeof(wchar_t));
        const auto name = Lower(std::filesystem::path(wide).string());
        if (pluginLoading) {
            // Gaps between successive loads before PostLoad attribute the plugin-load phase to each DLL.
            Mark("dll load", name);
            if (settings.loadSampler) {
                NoteModule(reinterpret_cast<std::uintptr_t>(data->base), data->size, name);
                std::wstring full(data->fullName && data->fullName->Buffer ? std::wstring_view(data->fullName->Buffer, data->fullName->Length / sizeof(wchar_t)) : std::wstring_view());
                for (auto& c : full) {
                    c = static_cast<wchar_t>(std::towlower(c));
                }
                if (full.find(L"\\skse\\plugins\\") != std::wstring::npos) {
                    std::lock_guard lock(moduleMutex);
                    currentLoad = name;
                }
            }
        }
        if (settings.skipLoadSleep) {
            ApplyCodeSkips(name, reinterpret_cast<std::uintptr_t>(data->base));
        }
    }

    void InstallCodeSkips()
    {
        for (auto& skip : codeSkips) {
            if (!settings.skipLoadSleep) {
                break;
            }
            if (const auto loaded = GetModuleHandleA(skip.module.c_str())) {
                ApplyCodeSkips(skip.module, reinterpret_cast<std::uintptr_t>(loaded));
            }
        }
        const auto registerNotification = reinterpret_cast<RegisterDllNotificationFn>(Export(L"ntdll.dll", "LdrRegisterDllNotification"));
        const bool ok = registerNotification && registerNotification(0, &OnDllNotification, nullptr, &dllCookie) == 0;
        Mark("code skips", std::format("{} listed, notification {}", codeSkips.size(), ok ? "on" : "failed"));
    }

    // ---- bShaderCache: persistent shader compile cache ----------------------------------------------------
    // D3DCompile and D3DCompileFromFile results are stored under a key over every argument that shapes the
    // output (source bytes or path, defines, entry point, target, flags, compiler build). Every file the
    // compiler opens during a compile (the source and its includes) is recorded with its size and content
    // hash; a stored result is served only when all of them still hash the same, so editing any shader or
    // include recompiles it. With a caller-supplied include handler, every name it was asked for and the bytes
    // it returned are stored too, and the handler must return the same bytes again before a result is served.

    struct Hasher
    {
        std::uint64_t a = 0xcbf29ce484222325ULL;
        std::uint64_t b = 0x6c62272e07bb0142ULL;
        void Add(const void* data, std::size_t size)
        {
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            for (std::size_t i = 0; i < size; ++i) {
                a = (a ^ bytes[i]) * 0x100000001b3ULL;
                b = (b ^ bytes[i]) * 0x00000100000001b3ULL + 0x9e3779b97f4a7c15ULL;
            }
        }
        void Text(const char* text) { text ? Add(text, std::strlen(text) + 1) : Add("\xff", 1); }
        void Wide(const wchar_t* text) { text ? Add(text, (std::wcslen(text) + 1) * sizeof(wchar_t)) : Add("\xff", 1); }
        void Number(std::uint64_t value) { Add(&value, sizeof(value)); }
        std::wstring Name() const { return std::format(L"{:016x}{:016x}", a, b); }
    };

    using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    using CreateFile2Fn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, void*);
    using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
        ID3DBlob**, ID3DBlob**);
    using D3DCompileFromFileFn = HRESULT(WINAPI*)(LPCWSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
        ID3DBlob**);
    using D3DCreateBlobFn = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);

    CreateFileWFn originalCreateFileW = nullptr;
    CreateFile2Fn originalCreateFile2 = nullptr;
    D3DCompileFn originalCompile = nullptr;
    D3DCompileFromFileFn originalCompileFromFile = nullptr;
    D3DCreateBlobFn createBlob = nullptr;
    std::uint64_t compilerSize = 0;

    thread_local std::vector<std::wstring>* compileDeps = nullptr;
    // D3DCompileFromFile may enter D3DCompile through its patched export; the inner call is passed straight
    // through so its includes land in the outer compile's dependency list and it is not counted twice.
    thread_local int compileDepth = 0;

    void RecordOpen(LPCWSTR name, DWORD access, HANDLE result)
    {
        if (!compileDeps || result == INVALID_HANDLE_VALUE || !name || (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA))) {
            return;
        }
        wchar_t full[MAX_PATH * 2]{};
        const auto n = GetFullPathNameW(name, static_cast<DWORD>(std::size(full)), full, nullptr);
        compileDeps->emplace_back(n && n < std::size(full) ? full : name);
    }

    HANDLE WINAPI HookedCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition,
        DWORD flags, HANDLE templateFile)
    {
        const auto result = originalCreateFileW(name, access, share, security, disposition, flags, templateFile);
        RecordOpen(name, access, result);
        return result;
    }

    HANDLE WINAPI HookedCreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disposition, void* extra)
    {
        const auto result = originalCreateFile2(name, access, share, disposition, extra);
        RecordOpen(name, access, result);
        return result;
    }

    struct FileStamp
    {
        std::uint64_t size = ~0ULL;
        std::uint64_t hash = 0;
        bool operator==(const FileStamp&) const = default;
    };

    std::mutex stampMutex;
    std::unordered_map<std::wstring, FileStamp> stamps;

    // Shader sources do not change while the game starts, so each file is hashed once per process.
    FileStamp Stamp(const std::wstring& path)
    {
        auto key = path;
        for (auto& c : key) {
            c = static_cast<wchar_t>(std::towlower(c));
        }
        {
            std::lock_guard lock(stampMutex);
            if (const auto it = stamps.find(key); it != stamps.end()) {
                return it->second;
            }
        }
        FileStamp stamp;
        const auto file = originalCreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            Hasher hasher;
            std::vector<std::uint8_t> buffer(1 << 16);
            std::uint64_t total = 0;
            DWORD got = 0;
            while (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) && got) {
                hasher.Add(buffer.data(), got);
                total += got;
            }
            CloseHandle(file);
            stamp = { total, hasher.a ^ (hasher.b << 1) };
        }
        std::lock_guard lock(stampMutex);
        stamps[key] = stamp;
        return stamp;
    }

    // What a caller-supplied include handler returned for one #include during the compile. Before a stored
    // result is served, the handler is asked for the same name again and must return the same bytes.
    struct IncludeDep
    {
        std::uint32_t type = 0;
        std::string name;
        FileStamp stamp;
    };

    FileStamp StampBytes(const void* data, std::size_t size)
    {
        Hasher hasher;
        hasher.Add(data, size);
        return { size, hasher.a ^ (hasher.b << 1) };
    }

    class RecordingInclude final : public ID3DInclude
    {
    public:
        RecordingInclude(ID3DInclude* inner, std::vector<IncludeDep>* deps) : inner(inner), deps(deps) {}
        HRESULT __stdcall Open(D3D_INCLUDE_TYPE type, LPCSTR name, LPCVOID parent, LPCVOID* data, UINT* bytes) override
        {
            const auto result = inner->Open(type, name, parent, data, bytes);
            if (SUCCEEDED(result) && data && bytes) {
                deps->push_back({ static_cast<std::uint32_t>(type), name ? name : "", StampBytes(*data, *bytes) });
            } else {
                failed = true;
            }
            return result;
        }
        HRESULT __stdcall Close(LPCVOID data) override { return inner->Close(data); }
        bool failed = false;

    private:
        ID3DInclude* inner;
        std::vector<IncludeDep>* deps;
    };

    bool IncludesStillMatch(ID3DInclude* include, const std::vector<IncludeDep>& deps)
    {
        for (const auto& dep : deps) {
            LPCVOID data = nullptr;
            UINT bytes = 0;
            if (FAILED(include->Open(static_cast<D3D_INCLUDE_TYPE>(dep.type), dep.name.c_str(), nullptr, &data, &bytes))) {
                return false;
            }
            const bool same = StampBytes(data, bytes) == dep.stamp;
            include->Close(data);
            if (!same) {
                return false;
            }
        }
        return true;
    }

    struct CacheEntry
    {
        std::vector<std::pair<std::wstring, FileStamp>> deps;
        std::vector<IncludeDep> includes;
        std::vector<std::uint8_t> code;
        std::vector<std::uint8_t> errors;
    };

    bool LoadEntry(const std::filesystem::path& path, CacheEntry& entry)
    {
        std::FILE* file = _wfopen(path.c_str(), L"rb");
        if (!file) {
            return false;
        }
        bool ok = false;
        auto read = [&](void* out, std::size_t size) { return std::fread(out, 1, size, file) == size; };
        std::uint32_t magic = 0, count = 0;
        if (read(&magic, 4) && magic == 0x3243534e && read(&count, 4) && count < 100000) {
            ok = true;
            for (std::uint32_t i = 0; ok && i < count; ++i) {
                std::uint32_t length = 0;
                FileStamp stamp;
                ok = read(&length, 4) && length < 4096;
                std::wstring name(length, L'\0');
                ok = ok && read(name.data(), length * sizeof(wchar_t)) && read(&stamp.size, 8) && read(&stamp.hash, 8);
                entry.deps.emplace_back(std::move(name), stamp);
            }
            std::uint32_t includeCount = 0;
            ok = ok && read(&includeCount, 4) && includeCount < 100000;
            for (std::uint32_t i = 0; ok && i < includeCount; ++i) {
                IncludeDep dep;
                std::uint32_t length = 0;
                ok = read(&dep.type, 4) && read(&length, 4) && length < 4096;
                dep.name.resize(length);
                ok = ok && read(dep.name.data(), length) && read(&dep.stamp.size, 8) && read(&dep.stamp.hash, 8);
                entry.includes.push_back(std::move(dep));
            }
            std::uint64_t codeSize = 0, errorSize = 0;
            ok = ok && read(&codeSize, 8) && codeSize < (1ULL << 28);
            if (ok) {
                entry.code.resize(codeSize);
                ok = read(entry.code.data(), codeSize) && read(&errorSize, 8) && errorSize < (1ULL << 24);
            }
            if (ok) {
                entry.errors.resize(errorSize);
                ok = read(entry.errors.data(), errorSize);
            }
        }
        std::fclose(file);
        return ok;
    }

    std::atomic<unsigned long long> cacheBytesWritten{ 0 };

    void StoreEntry(const std::filesystem::path& path, const std::vector<std::wstring>& deps, const std::vector<IncludeDep>& includes, ID3DBlob* code,
        ID3DBlob* errors)
    {
        std::vector<std::wstring> unique;
        for (const auto& dep : deps) {
            if (std::find(unique.begin(), unique.end(), dep) == unique.end()) {
                unique.push_back(dep);
            }
        }
        const auto temporary = std::filesystem::path(path).concat(std::format(L".{}.tmp", GetCurrentThreadId()));
        std::FILE* file = _wfopen(temporary.c_str(), L"wb");
        if (!file) {
            return;
        }
        auto write = [&](const void* data, std::size_t size) { std::fwrite(data, 1, size, file); };
        const std::uint32_t magic = 0x3243534e, count = static_cast<std::uint32_t>(unique.size());
        write(&magic, 4);
        write(&count, 4);
        for (const auto& dep : unique) {
            const auto stamp = Stamp(dep);
            const auto length = static_cast<std::uint32_t>(dep.size());
            write(&length, 4);
            write(dep.data(), length * sizeof(wchar_t));
            write(&stamp.size, 8);
            write(&stamp.hash, 8);
        }
        const auto includeCount = static_cast<std::uint32_t>(includes.size());
        write(&includeCount, 4);
        for (const auto& dep : includes) {
            const auto length = static_cast<std::uint32_t>(dep.name.size());
            write(&dep.type, 4);
            write(&length, 4);
            write(dep.name.data(), length);
            write(&dep.stamp.size, 8);
            write(&dep.stamp.hash, 8);
        }
        const std::uint64_t codeSize = code->GetBufferSize(), errorSize = errors ? errors->GetBufferSize() : 0;
        write(&codeSize, 8);
        write(code->GetBufferPointer(), codeSize);
        write(&errorSize, 8);
        if (errorSize) {
            write(errors->GetBufferPointer(), errorSize);
        }
        const auto size = std::ftell(file);
        std::fclose(file);
        if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            cacheBytesWritten.fetch_add(static_cast<unsigned long long>(size));
        } else {
            DeleteFileW(temporary.c_str());
        }
    }

    ID3DInclude* const standardInclude = reinterpret_cast<ID3DInclude*>(static_cast<std::uintptr_t>(1));

    struct CompileStats
    {
        int calls = 0;
        int hits = 0;
        int stored = 0;
        int uncacheable = 0;
        double ms = 0.0;
    };
    std::mutex statsMutex;
    std::map<std::string, CompileStats> compileStats;

    HRESULT Compile(const void* caller, Hasher key, ID3DInclude* include, bool needsDeps,
        const std::function<HRESULT(ID3DInclude*, ID3DBlob**, ID3DBlob**)>& compile, ID3DBlob** code, ID3DBlob** errors)
    {
        if (compileDepth > 0) {
            return compile(include, code, errors);
        }
        const bool custom = include != nullptr && include != standardInclude;
        const bool cacheable = true;
        const auto began = Now();
        const auto module = ModuleOf(caller);
        int hit = 0, stored = 0;
        HRESULT result = E_FAIL;
        const bool useCache = settings.shaderCache && cacheable && code && createBlob && !settings.cacheDir.empty();
        const auto path = std::filesystem::path(settings.cacheDir) / (key.Name() + L".bin");
        CacheEntry entry;
        if (useCache && LoadEntry(path, entry)) {
            bool valid = true;
            for (const auto& [dep, stamp] : entry.deps) {
                if (!(Stamp(dep) == stamp)) {
                    valid = false;
                    break;
                }
            }
            if (valid && !entry.includes.empty()) {
                valid = custom && IncludesStillMatch(include, entry.includes);
            }
            ID3DBlob* blob = nullptr;
            if (valid && SUCCEEDED(createBlob(entry.code.size(), &blob))) {
                std::memcpy(blob->GetBufferPointer(), entry.code.data(), entry.code.size());
                *code = blob;
                if (errors) {
                    *errors = nullptr;
                    ID3DBlob* messages = nullptr;
                    if (!entry.errors.empty() && SUCCEEDED(createBlob(entry.errors.size(), &messages))) {
                        std::memcpy(messages->GetBufferPointer(), entry.errors.data(), entry.errors.size());
                        *errors = messages;
                    }
                }
                hit = 1;
                result = S_OK;
            }
        }
        if (!hit) {
            std::vector<std::wstring> deps;
            std::vector<IncludeDep> includes;
            RecordingInclude recorder(include, &includes);
            ID3DBlob* localErrors = nullptr;
            ID3DBlob** errorsOut = errors ? errors : &localErrors;
            compileDeps = useCache ? &deps : nullptr;
            compileDepth += 1;
            result = compile(useCache && custom ? &recorder : include, code, errorsOut);
            compileDepth -= 1;
            compileDeps = nullptr;
            if (useCache && SUCCEEDED(result) && *code && !recorder.failed && (!needsDeps || !deps.empty())) {
                StoreEntry(path, deps, includes, *code, *errorsOut);
                stored = 1;
            }
            if (localErrors) {
                localErrors->Release();
            }
        }
        const auto ms = Now() - began;
        std::lock_guard lock(statsMutex);
        auto& stats = compileStats[module];
        stats.calls += 1;
        stats.hits += hit;
        stats.stored += stored;
        stats.uncacheable += cacheable ? 0 : 1;
        stats.ms += ms;
        return result;
    }

    void AddDefines(Hasher& key, const D3D_SHADER_MACRO* defines)
    {
        for (; defines && defines->Name; ++defines) {
            key.Text(defines->Name);
            key.Text(defines->Definition);
        }
        key.Text("--");
    }

    HRESULT WINAPI HookedCompile(LPCVOID source, SIZE_T size, LPCSTR sourceName, const D3D_SHADER_MACRO* defines, ID3DInclude* include,
        LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors)
    {
        Hasher key;
        key.Text("D3DCompile");
        key.Number(compilerSize);
        key.Number(size);
        key.Add(source, size);
        key.Text(sourceName);
        AddDefines(key, defines);
        key.Number(include == nullptr ? 0 : include == standardInclude ? 1 : 2);
        key.Text(entry);
        key.Text(target);
        key.Number(flags1);
        key.Number(flags2);
        return Compile(_ReturnAddress(), key, include, false, [&](ID3DInclude* i, ID3DBlob** c, ID3DBlob** e) {
            return originalCompile(source, size, sourceName, defines, i, entry, target, flags1, flags2, c, e);
        }, code, errors);
    }

    HRESULT WINAPI HookedCompileFromFile(LPCWSTR fileName, const D3D_SHADER_MACRO* defines, ID3DInclude* include, LPCSTR entry, LPCSTR target,
        UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors)
    {
        Hasher key;
        key.Text("D3DCompileFromFile");
        key.Number(compilerSize);
        wchar_t full[MAX_PATH * 2]{};
        const auto n = fileName ? GetFullPathNameW(fileName, static_cast<DWORD>(std::size(full)), full, nullptr) : 0;
        key.Wide(n && n < std::size(full) ? full : fileName);
        AddDefines(key, defines);
        key.Number(include == nullptr ? 0 : include == standardInclude ? 1 : 2);
        key.Text(entry);
        key.Text(target);
        key.Number(flags1);
        key.Number(flags2);
        return Compile(_ReturnAddress(), key, include, true, [&](ID3DInclude* i, ID3DBlob** c, ID3DBlob** e) {
            return originalCompileFromFile(fileName, defines, i, entry, target, flags1, flags2, c, e);
        }, code, errors);
    }

    void InstallShaderHooks()
    {
        auto compiler = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!compiler) {
            compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        if (!compiler) {
            Mark("shader cache", "no d3dcompiler_47.dll");
            return;
        }
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(compiler, path, MAX_PATH);
        std::error_code error;
        compilerSize = std::filesystem::file_size(path, error);
        Mark("shader compiler", std::filesystem::path(path).string() + std::format("\t{} bytes", compilerSize));
        createBlob = reinterpret_cast<D3DCreateBlobFn>(GetProcAddress(compiler, "D3DCreateBlob"));
        if (settings.shaderCache) {
            std::filesystem::create_directories(settings.cacheDir, error);
            Mark("shader cache dir", std::filesystem::path(settings.cacheDir).string());
            Hook(Export(L"kernelbase.dll", "CreateFileW"), &HookedCreateFileW, &originalCreateFileW, "CreateFileW");
            Hook(Export(L"kernelbase.dll", "CreateFile2"), &HookedCreateFile2, &originalCreateFile2, "CreateFile2");
        }
        if (!originalCreateFileW) {
            originalCreateFileW = reinterpret_cast<CreateFileWFn>(Export(L"kernelbase.dll", "CreateFileW"));
        }
        Hook(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")), &HookedCompile, &originalCompile, "D3DCompile");
        Hook(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompileFromFile")), &HookedCompileFromFile, &originalCompileFromFile,
            "D3DCompileFromFile");
    }

    void LogShaderSummary(const char* when)
    {
        std::lock_guard lock(statsMutex);
        for (const auto& [module, stats] : compileStats) {
            Mark("shader summary", std::format("{}\t{}\tcalls {} hits {} stored {} uncacheable {} ms {:.1f}", when, module, stats.calls, stats.hits,
                                         stats.stored, stats.uncacheable, stats.ms));
        }
        std::error_code error;
        std::uint64_t files = 0, bytes = 0;
        for (const auto& item : std::filesystem::directory_iterator(settings.cacheDir, error)) {
            files += 1;
            bytes += item.file_size(error);
        }
        Mark("shader cache size", std::format("{}\tfiles {} bytes {} written {}", when, files, bytes, cacheBytesWritten.load()));
    }

    // ---- bDeferDataLoaded / sDeferParallel: DataLoaded handlers off the critical path -------------------------------------------
    // The game opens the main menu only after every DataLoaded listener has returned, one after another on the
    // init thread. Listed modules whose DataLoaded work only prepares their own in-game UI get that message on
    // a worker thread started after the last listener, so the menu opens while they finish. The worker is
    // joined before any listener sees a later SKSE message (a load, a new game, a save), so nothing that
    // follows the menu can observe their state half-built.

    // Listeners in sDeferMain, and with sDeferFrom set every listener from that module on (the tail), run on the
    // main thread instead, one per frame as SKSE tasks after the menu opens: some of them build 3D or physics
    // objects, which need the per-thread Havok state that only the game's own threads have. All deferred
    // listeners, worker or main, run strictly one at a time in their original dispatch order: a shared cursor
    // says whose turn it is, so none of them can see another half-done or run before one it used to follow.

    struct Deferred
    {
        Callback callback;
        std::string module;
        Msg message;
        bool onMain = false;
    };
    std::mutex deferMutex;
    std::vector<Deferred> deferred;  // dispatch order
    std::thread deferThread;
    bool deferStarted = false;
    bool deferJoined = false;
    bool deferTail = false;
    std::mutex cursorMutex;
    std::condition_variable cursorCv;
    std::size_t deferCursor = 0;
    bool deferRunning = false;

    void RunOne(Deferred& item, const char* where)
    {
        const auto began = Now();
        Mark("deferred begin", std::format("{}\t{}", item.module, where));
        item.callback(&item.message);
        Mark("deferred end", std::format("{}\t{:.2f}\t{}", item.module, Now() - began, where));
    }

    // Runs the item at the cursor if it belongs to this executor (`main`), then advances the cursor. With `wait`,
    // blocks until such an item comes up or everything is done. Returns false once nothing is left.
    bool RunTurn(bool main, bool wait, const char* where)
    {
        std::unique_lock lock(cursorMutex);
        auto mine = [&] { return deferCursor >= deferred.size() || (!deferRunning && deferred[deferCursor].onMain == main); };
        if (wait) {
            cursorCv.wait(lock, mine);
        } else if (!mine()) {
            return true;
        }
        if (deferCursor >= deferred.size()) {
            return false;
        }
        auto& item = deferred[deferCursor];
        deferRunning = true;
        lock.unlock();
        RunOne(item, where);
        lock.lock();
        deferRunning = false;
        ++deferCursor;
        cursorCv.notify_all();
        return deferCursor < deferred.size();
    }

    // sDeferParallel: a listed module's DataLoaded handler starts on its own thread at its turn in the dispatch,
    // and the dispatch goes on without it. It must only read game data (Modex reads plugin files to build its own
    // cell list). It is joined before any other deferred handler runs and before any load.
    std::mutex parallelMutex;
    std::vector<std::thread> parallelThreads;

    void JoinParallel(const char* why)
    {
        std::lock_guard lock(parallelMutex);
        if (parallelThreads.empty()) {
            return;
        }
        const auto began = Now();
        for (auto& thread : parallelThreads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        parallelThreads.clear();
        Mark("parallel joined", std::format("{}\twaited {:.1f} ms", why, Now() - began));
    }

    void RunDeferred()
    {
        JoinParallel("worker");
        while (RunTurn(false, true, "worker")) {
        }
        Flush();
    }

    void MainTask()
    {
        if (RunTurn(true, false, "main")) {
            SKSE::GetTaskInterface()->AddTask(MainTask);
        } else {
            Flush();
        }
    }

    void StartDeferred(const char* why)
    {
        std::lock_guard lock(deferMutex);
        if (deferStarted || deferred.empty()) {
            return;
        }
        deferStarted = true;
        const auto onMain = std::count_if(deferred.begin(), deferred.end(), [](const Deferred& d) { return d.onMain; });
        Mark("deferred start", std::format("{}\tworker {} main {}", why, deferred.size() - onMain, onMain));
        deferThread = std::thread(RunDeferred);
        if (onMain) {
            SKSE::GetTaskInterface()->AddTask(MainTask);
        }
    }

    void JoinDeferred(const char* why)
    {
        JoinParallel(why);
        std::lock_guard lock(deferMutex);
        if (deferJoined || deferred.empty()) {
            return;
        }
        deferJoined = true;
        const auto began = Now();
        JoinParallel(why);
        if (!deferStarted) {
            deferStarted = true;
            deferThread = std::thread(RunDeferred);
        }
        while (RunTurn(true, true, "main join")) {
        }
        if (deferThread.joinable()) {
            deferThread.join();
        }
        Mark("deferred joined", std::format("{}\twaited {:.1f} ms", why, Now() - began));
    }

    bool IsJoinMessage(std::uint32_t type)
    {
        using M = SKSE::MessagingInterface;
        return type == M::kPreLoadGame || type == M::kPostLoadGame || type == M::kNewGame || type == M::kSaveGame || type == M::kDeleteGame;
    }

    // ---- markers: per-listener SKSE message timing ---------------------------------------------------
    // SKSE keeps one messaging interface table for every plugin. Its RegisterListener slot is replaced while
    // this plugin loads (first, by file name), so every later registration hands SKSE a numbered thunk that
    // times the plugin's own callback.

    struct RawMessaging
    {
        std::uint32_t version;
        bool (*registerListener)(std::uint32_t, const char*, void*);
        bool (*dispatch)(std::uint32_t, std::uint32_t, void*, std::uint32_t, const char*);
        void* (*getEventDispatcher)(std::uint32_t);
    };
    using RegisterFn = bool (*)(std::uint32_t, const char*, void*);
    RegisterFn originalRegister = nullptr;

    struct Slot
    {
        Callback callback = nullptr;
        std::string module;
        bool skse = false;
        bool defer = false;
    };
    constexpr std::size_t slotLimit = 1024;
    std::array<Slot, slotLimit> slots;
    std::mutex slotMutex;
    std::size_t slotsUsed = 0;
    std::atomic<int> skseListeners{ 0 };
    std::atomic<int> dataLoadedSeen{ 0 };

    const char* MessageName(std::uint32_t type)
    {
        using M = SKSE::MessagingInterface;
        switch (type) {
        case M::kPostLoad: return "PostLoad";
        case M::kPostPostLoad: return "PostPostLoad";
        case M::kPreLoadGame: return "PreLoadGame";
        case M::kPostLoadGame: return "PostLoadGame";
        case M::kSaveGame: return "SaveGame";
        case M::kDeleteGame: return "DeleteGame";
        case M::kInputLoaded: return "InputLoaded";
        case M::kNewGame: return "NewGame";
        case M::kDataLoaded: return "DataLoaded";
        default: return nullptr;
        }
    }

    void AfterDataLoadedListener()
    {
        if (dataLoadedSeen.fetch_add(1) + 1 == skseListeners.load()) {
            Mark("dataloaded dispatch end");
            Flush();
            StartDeferred("dispatch end");
        }
    }

    // ---- [KidCache] iMode: KID result cache -------------------------------------------------------------------
    // Keyword Item Distributor's DataLoaded work adds keywords to forms and creates the keywords its INIs name but
    // no plugin defines. Mode 1 runs it as usual, diffs every keyword list before and after it, compares the diff
    // with the stored one for the same key (logging EQUAL or the mismatch count) and stores it. Mode 2 serves the
    // stored diff instead of running KID, but only when the keyword state before KID hashes the same as when it
    // was captured: it creates the same keywords in the same order the way KID does, applies the additions, then
    // hashes the state again and logs whether it equals the state KID itself left. Anything else falls back to
    // running KID and capturing.
    // Keywords created at runtime get a different FormID per process, so they are identified by editor ID in
    // the diff and in the state hashes.
    // Key: load order with each plugin's size and time, every Data\*_KID.ini by content, and every listener DLL's
    // size and time (the handlers that run before KID can change what its filters see).

    using KeywordKey = std::uint64_t;
    using KeywordMap = std::unordered_map<RE::FormID, std::vector<KeywordKey>>;
    constexpr KeywordKey createdFlag = 1ULL << 63;

    std::uint64_t Mix(std::uint64_t value)
    {
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33;
        value *= 0xc4ceb9fe1a85ec53ULL;
        return value ^ (value >> 33);
    }

    bool IsCreated(RE::FormID id) { return (id >> 24) == 0xFF; }

    KeywordKey KeyOf(RE::BGSKeyword* keyword)
    {
        if (!keyword) {
            return 0;
        }
        const auto id = keyword->GetFormID();
        if (!IsCreated(id)) {
            return id;
        }
        Hasher hasher;
        hasher.Text(keyword->GetFormEditorID());
        return createdFlag | (hasher.a & ~createdFlag);
    }

    template <class F>
    void ForEachKeywordForm(F&& visit)
    {
        const auto [map, lock] = RE::TESForm::GetAllForms();
        RE::BSReadLockGuard guard{ lock.get() };
        if (!map) {
            return;
        }
        for (auto& [id, form] : *map) {
            if (form) {
                if (auto* keywords = form->As<RE::BGSKeywordForm>()) {
                    visit(id, keywords);
                }
            }
        }
    }

    std::uint64_t HashList(RE::FormID id, const std::vector<KeywordKey>& list)
    {
        std::uint64_t h = Mix(id);
        for (const auto k : list) {
            h = Mix(h ^ k);
        }
        return h;
    }

    std::uint64_t KeywordStateHash()
    {
        std::uint64_t sum = 0;
        std::vector<KeywordKey> list;
        ForEachKeywordForm([&](RE::FormID id, RE::BGSKeywordForm* form) {
            if (IsCreated(id)) {
                return;
            }
            list.clear();
            for (std::uint32_t i = 0; i < form->numKeywords; ++i) {
                list.push_back(KeyOf(form->keywords[i]));
            }
            sum += HashList(id, list);
        });
        return sum;
    }

    // Created forms themselves are left out: their FormIDs change per process and KID does not add keywords
    // to them.
    KeywordMap KeywordSnapshot(std::map<RE::FormID, std::string>* created = nullptr)
    {
        KeywordMap out;
        ForEachKeywordForm([&](RE::FormID id, RE::BGSKeywordForm* form) {
            if (IsCreated(id)) {
                return;
            }
            auto& list = out[id];
            list.reserve(form->numKeywords);
            for (std::uint32_t i = 0; i < form->numKeywords; ++i) {
                auto* keyword = form->keywords[i];
                list.push_back(KeyOf(keyword));
                if (created && keyword && IsCreated(keyword->GetFormID())) {
                    (*created)[keyword->GetFormID()] = keyword->GetFormEditorID();
                }
            }
        });
        return out;
    }

    // ---- check: form state at the first load ---------------------------------------------------------
    // Deferred DataLoaded handlers finish while the main menu is up, so whether they left the same data as when
    // they ran in place is checked directly: at the first PreLoadGame, after the deferred work is joined, every
    // form is hashed over the fields DataLoaded distributors and patchers write (keywords as a set, leveled list
    // entries, container entries, spells, perks, name, value, weight, enchantment, pickup and putdown sounds,
    // armor rating, attack damage, model, race). Per-form hashes are summed so map order does not matter;
    // forms created at runtime and references to them are named by editor ID because their FormIDs change per
    // process. The total and a per-type breakdown are logged for comparison between arms.

    std::uint64_t RefKey(const RE::TESForm* form)
    {
        if (!form) {
            return 0;
        }
        const auto id = form->GetFormID();
        if (!IsCreated(id)) {
            return id;
        }
        Hasher hasher;
        hasher.Number(static_cast<std::uint64_t>(form->GetFormType()));
        hasher.Text(form->GetFormEditorID());
        return createdFlag | (hasher.a & ~createdFlag);
    }

    // Per-component sums for NPCs, to say which field differs when their total does.
    constexpr int formParts = 12;
    std::array<std::uint64_t, formParts>* formPartSums = nullptr;
    std::array<std::uint64_t, formParts> partSums{}, createdPartSums{};
    int formPart = 0;

    std::uint64_t FormHash(RE::TESForm* form)
    {
        std::uint64_t h = Mix(RefKey(form) ^ (static_cast<std::uint64_t>(form->GetFormType()) << 40));
        auto add = [&](std::uint64_t v) {
            h = Mix(h ^ v);
            if (formPartSums) {
                (*formPartSums)[formPart] += Mix(RefKey(form) ^ Mix(v + formPart));
            }
        };
        auto addText = [&](const char* text) {
            Hasher hasher;
            hasher.Text(text);
            add(hasher.a);
        };
        formPart = 0;
        if (auto* keywords = form->As<RE::BGSKeywordForm>()) {
            std::vector<std::uint64_t> list;
            for (std::uint32_t i = 0; i < keywords->numKeywords; ++i) {
                list.push_back(KeyOf(keywords->keywords[i]));
            }
            std::sort(list.begin(), list.end());
            add(0x10 + list.size());
            for (const auto k : list) {
                add(k);
            }
        }
        formPart = 1;
        if (auto* leveled = form->As<RE::TESLeveledList>()) {
            add(0x20);
            add(static_cast<std::uint8_t>(leveled->chanceNone));
            add(static_cast<std::uint64_t>(leveled->llFlags));
            add(RefKey(leveled->chanceGlobal));
            for (const auto& entry : leveled->entries) {
                add(RefKey(entry.form));
                add((static_cast<std::uint64_t>(entry.level) << 16) | entry.count);
            }
        }
        formPart = 2;
        if (auto* container = form->As<RE::TESContainer>()) {
            add(0x30 + container->numContainerObjects);
            for (std::uint32_t i = 0; i < container->numContainerObjects; ++i) {
                if (const auto* entry = container->containerObjects ? container->containerObjects[i] : nullptr) {
                    add(RefKey(entry->obj));
                    add(static_cast<std::uint32_t>(entry->count));
                }
            }
        }
        formPart = 3;
        if (auto* spells = form->As<RE::TESSpellList>(); spells && spells->actorEffects) {
            const auto* e = spells->actorEffects;
            add(0x40);
            for (std::uint32_t i = 0; e->spells && i < e->numSpells; ++i) {
                add(RefKey(e->spells[i]));
            }
            for (std::uint32_t i = 0; e->levSpells && i < e->numlevSpells; ++i) {
                add(RefKey(e->levSpells[i]));
            }
            for (std::uint32_t i = 0; e->shouts && i < e->numShouts; ++i) {
                add(RefKey(e->shouts[i]));
            }
        }
        formPart = 4;
        if (auto* perks = form->As<RE::BGSPerkRankArray>()) {
            add(0x50 + perks->perkCount);
            for (std::uint32_t i = 0; perks->perks && i < perks->perkCount; ++i) {
                add(RefKey(perks->perks[i].perk));
                add(static_cast<std::uint8_t>(perks->perks[i].currentRank));
            }
        }
        formPart = 5;
        if (auto* name = form->As<RE::TESFullName>()) {
            addText(name->fullName.c_str());
        }
        formPart = 6;
        if (auto* value = form->As<RE::TESValueForm>()) {
            add(0x60 ^ static_cast<std::uint32_t>(value->value));
        }
        formPart = 6;
        if (auto* weight = form->As<RE::TESWeightForm>()) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &weight->weight, 4);
            add(0x70 ^ bits);
        }
        formPart = 7;
        if (auto* enchantable = form->As<RE::TESEnchantableForm>()) {
            add(RefKey(enchantable->formEnchanting));
            add(enchantable->amountofEnchantment);
        }
        formPart = 7;
        if (auto* sounds = form->As<RE::BGSPickupPutdownSounds>()) {
            add(RefKey(sounds->pickupSound));
            add(RefKey(sounds->putdownSound));
        }
        formPart = 8;
        if (auto* model = form->As<RE::TESModel>()) {
            addText(model->GetModel());
        }
        formPart = 9;
        if (auto* race = form->As<RE::TESRaceForm>()) {
            add(RefKey(race->race));
        }
        formPart = 10;
        if (auto* damage = form->As<RE::TESAttackDamageForm>()) {
            add(0x80 ^ damage->attackDamage);
        }
        formPart = 10;
        if (auto* armor = form->As<RE::TESObjectARMO>()) {
            add(0x90 ^ armor->armorRating);
        }
        return h;
    }

    bool formHashDone = false;

    void LogFormStateHash(const char* when)
    {
        if (!settings.formHash || formHashDone) {
            return;
        }
        formHashDone = true;
        const auto began = Now();
        std::map<int, std::pair<std::uint64_t, std::uint64_t>> byType;
        std::uint64_t total = 0, count = 0, files = 0;
        {
            const auto [map, lock] = RE::TESForm::GetAllForms();
            RE::BSReadLockGuard guard{ lock.get() };
            if (map) {
                for (auto& [id, form] : *map) {
                    if (!form) {
                        continue;
                    }
                    const bool npc = form->GetFormType() == RE::FormType::NPC;
                    formPartSums = npc ? (IsCreated(id) ? &createdPartSums : &partSums) : nullptr;
                    const auto h = FormHash(form);
                    formPartSums = nullptr;
                    if (auto* array = form->sourceFiles.array) {
                        std::uint64_t f = Mix(RefKey(form) ^ array->size());
                        for (auto* file : *array) {
                            for (const char* c = file ? file->GetFilename().data() : ""; *c; ++c) {
                                f = Mix(f ^ static_cast<unsigned char>(*c));
                            }
                            f = Mix(f ^ 0xff);
                        }
                        files += f;
                    }
                    total += h;
                    ++count;
                    auto& t = byType[static_cast<int>(form->GetFormType())];
                    t.first += 1;
                    t.second += h;
                }
            }
        }
        Mark("form state", std::format("{}\t{:016x}\tforms {}\t{:.0f} ms", when, total, count, Now() - began));
        Mark("form state files", std::format("{}\t{:016x}", when, files));
        for (const auto& [type, v] : byType) {
            Mark("form state type", std::format("{}\t{}\t{:016x}", type, v.first, v.second));
        }
        // Parts: 0 keywords, 1 leveled, 2 container, 3 spells, 4 perks, 5 name, 6 value/weight, 7 enchantment/sounds,
        // 8 model, 9 race, 10 damage/armor. Columns: plugin-defined NPCs, runtime-created NPCs.
        for (int i = 0; i < formParts; ++i) {
            Mark("form state npc part", std::format("{}\t{:016x}\t{:016x}", i, partSums[i], createdPartSums[i]));
        }
        Flush();
    }

    struct KidDiff
    {
        std::uint64_t before = 0;
        std::uint64_t after = 0;
        std::vector<std::string> created;  // editor IDs in creation order
        std::map<RE::FormID, std::pair<std::vector<KeywordKey>, std::vector<KeywordKey>>> forms;  // added, removed
    };

    KidDiff Diff(const KeywordMap& before, const KeywordMap& after)
    {
        KidDiff diff;
        for (const auto& [id, list] : after) {
            const auto it = before.find(id);
            std::vector<KeywordKey> added, removed;
            for (const auto k : list) {
                if (it == before.end() || std::find(it->second.begin(), it->second.end(), k) == it->second.end()) {
                    added.push_back(k);
                }
            }
            if (it != before.end()) {
                for (const auto k : it->second) {
                    if (std::find(list.begin(), list.end(), k) == list.end()) {
                        removed.push_back(k);
                    }
                }
            }
            if (!added.empty() || !removed.empty()) {
                diff.forms[id] = { std::move(added), std::move(removed) };
            }
        }
        return diff;
    }

    void AddStamp(Hasher& key, const std::wstring& path)
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        key.Wide(path.c_str());
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
            key.Number((static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
            key.Number((static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime);
        } else {
            key.Number(~0ULL);
        }
    }

    std::wstring Widen(std::string_view text)
    {
        return std::filesystem::path(std::string(text)).wstring();
    }

    std::wstring KidKey(const std::vector<std::string>& listenerModules)
    {
        Hasher key;
        key.Text("kid-v2");
        std::size_t files = 0;
        if (const auto data = RE::TESDataHandler::GetSingleton()) {
            for (auto* list : { &data->compiledFileCollection.files, &data->compiledFileCollection.smallFiles }) {
                for (const auto* file : *list) {
                    if (file) {
                        AddStamp(key, L"Data\\" + Widen(file->GetFilename()));
                        files += 1;
                    }
                }
                key.Text("|");
            }
        }
        std::vector<std::wstring> inis;
        WIN32_FIND_DATAW find{};
        if (const auto handle = FindFirstFileW(L"Data\\*_KID.ini", &find); handle != INVALID_HANDLE_VALUE) {
            do {
                inis.emplace_back(find.cFileName);
            } while (FindNextFileW(handle, &find));
            FindClose(handle);
        }
        std::sort(inis.begin(), inis.end());
        for (const auto& name : inis) {
            const auto stamp = Stamp(L"Data\\" + name);
            key.Wide(name.c_str());
            key.Number(stamp.size);
            key.Number(stamp.hash);
        }
        for (const auto& module : listenerModules) {
            // This plugin only times and replays KID, so its own rebuilds do not change what KID would do.
            if (module == "!!nspstartup.dll") {
                continue;
            }
            wchar_t path[MAX_PATH]{};
            if (const auto handle = GetModuleHandleA(module.c_str()); handle && GetModuleFileNameW(handle, path, MAX_PATH)) {
                AddStamp(key, path);
            }
        }
        Mark("kid key", std::format("files {} inis {} dlls {}", files, inis.size(), listenerModules.size()));
        return key.Name();
    }

    bool SaveDiff(const std::filesystem::path& path, const KidDiff& diff)
    {
        const auto temporary = std::filesystem::path(path).concat(L".tmp");
        std::FILE* file = _wfopen(temporary.c_str(), L"wb");
        if (!file) {
            return false;
        }
        auto put = [&](const void* data, std::size_t size) { std::fwrite(data, 1, size, file); };
        const std::uint32_t magic = 0x3244494b;
        const auto createdCount = static_cast<std::uint32_t>(diff.created.size());
        const auto count = static_cast<std::uint32_t>(diff.forms.size());
        put(&magic, 4);
        put(&diff.before, 8);
        put(&diff.after, 8);
        put(&createdCount, 4);
        for (const auto& name : diff.created) {
            const auto length = static_cast<std::uint32_t>(name.size());
            put(&length, 4);
            put(name.data(), length);
        }
        put(&count, 4);
        for (const auto& [id, lists] : diff.forms) {
            const auto added = static_cast<std::uint32_t>(lists.first.size()), removed = static_cast<std::uint32_t>(lists.second.size());
            put(&id, 4);
            put(&added, 4);
            put(lists.first.data(), added * 8);
            put(&removed, 4);
            put(lists.second.data(), removed * 8);
        }
        const auto size = std::ftell(file);
        std::fclose(file);
        Mark("kid file", std::format("{} bytes", size));
        return MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    }

    bool LoadDiff(const std::filesystem::path& path, KidDiff& diff)
    {
        std::FILE* file = _wfopen(path.c_str(), L"rb");
        if (!file) {
            return false;
        }
        auto get = [&](void* out, std::size_t size) { return std::fread(out, 1, size, file) == size; };
        std::uint32_t magic = 0, createdCount = 0, count = 0;
        bool ok = get(&magic, 4) && magic == 0x3244494b && get(&diff.before, 8) && get(&diff.after, 8) && get(&createdCount, 4) &&
                  createdCount < 1'000'000;
        for (std::uint32_t i = 0; ok && i < createdCount; ++i) {
            std::uint32_t length = 0;
            ok = get(&length, 4) && length < 4096;
            std::string name(length, '\0');
            ok = ok && get(name.data(), length);
            diff.created.push_back(std::move(name));
        }
        ok = ok && get(&count, 4) && count < 10'000'000;
        for (std::uint32_t i = 0; ok && i < count; ++i) {
            RE::FormID id = 0;
            std::uint32_t added = 0, removed = 0;
            ok = get(&id, 4) && get(&added, 4) && added < 4096;
            std::vector<KeywordKey> a(added), r;
            ok = ok && get(a.data(), added * 8) && get(&removed, 4) && removed < 4096;
            if (ok) {
                r.resize(removed);
                ok = get(r.data(), removed * 8);
            }
            diff.forms[id] = { std::move(a), std::move(r) };
        }
        std::fclose(file);
        return ok;
    }

    int kidMode = 0;
    std::string kidModule = "po3_keyworditemdistributor.dll";

    // Replays a stored diff. Every form and plugin-defined keyword is resolved before anything changes; a miss
    // returns false with the state untouched.
    bool ApplyDiff(const KidDiff& diff)
    {
        std::unordered_map<KeywordKey, RE::BGSKeyword*> resolved;
        auto resolve = [&](KeywordKey key) -> RE::BGSKeyword* {
            if (const auto it = resolved.find(key); it != resolved.end()) {
                return it->second;
            }
            auto* keyword = (key & createdFlag) ? nullptr : RE::TESForm::LookupByID<RE::BGSKeyword>(static_cast<RE::FormID>(key));
            resolved[key] = keyword;
            return keyword;
        };
        std::vector<std::pair<RE::BGSKeywordForm*, const std::pair<std::vector<KeywordKey>, std::vector<KeywordKey>>*>> plan;
        plan.reserve(diff.forms.size());
        for (const auto& [id, lists] : diff.forms) {
            auto* form = RE::TESForm::LookupByID(id);
            auto* keywords = form ? form->As<RE::BGSKeywordForm>() : nullptr;
            if (!keywords) {
                Mark("kid replay", std::format("missing form {:08X}", id));
                return false;
            }
            for (const auto k : lists.first) {
                if (!(k & createdFlag) && !resolve(k)) {
                    Mark("kid replay", std::format("missing keyword {:08X}", static_cast<RE::FormID>(k)));
                    return false;
                }
            }
            plan.push_back({ keywords, &lists });
        }
        // Same steps KID takes for an editor ID no plugin defines: a new keyword from the form factory, named,
        // and appended to the data handler's keyword array.
        const auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::BGSKeyword>();
        auto* data = RE::TESDataHandler::GetSingleton();
        for (const auto& name : diff.created) {
            auto* keyword = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(name);
            if (!keyword && factory && data) {
                keyword = factory->Create();
                if (keyword) {
                    keyword->formEditorID = name;
                    data->GetFormArray<RE::BGSKeyword>().push_back(keyword);
                }
            }
            if (!keyword) {
                Mark("kid replay", std::format("could not create keyword {}", name));
                return false;
            }
            resolved[KeyOf(keyword)] = keyword;
        }
        std::vector<RE::BGSKeyword*> add, remove;
        for (auto& [form, lists] : plan) {
            add.clear();
            remove.clear();
            for (const auto k : lists->first) {
                if (auto* keyword = resolve(k)) {
                    add.push_back(keyword);
                }
            }
            for (const auto k : lists->second) {
                if (auto* keyword = resolve(k)) {
                    remove.push_back(keyword);
                }
            }
            if (!remove.empty()) {
                form->RemoveKeywords(remove);
            }
            if (!add.empty()) {
                form->AddKeywords(add);
            }
        }
        return true;
    }

    void CaptureKid(Callback callback, Msg* message, const std::filesystem::path& path, const KidDiff* previous)
    {
        auto began = Now();
        const auto before = KeywordSnapshot();
        const auto beforeMs = Now() - began;
        began = Now();
        callback(message);
        const auto kidMs = Now() - began;
        began = Now();
        std::map<RE::FormID, std::string> createdById;
        const auto after = KeywordSnapshot(&createdById);
        auto diff = Diff(before, after);
        for (const auto& [id, list] : before) {
            diff.before += HashList(id, list);
        }
        for (const auto& [id, list] : after) {
            diff.after += HashList(id, list);
        }
        for (const auto& [id, name] : createdById) {
            diff.created.push_back(name);
        }
        std::size_t added = 0;
        for (const auto& [id, lists] : diff.forms) {
            added += lists.first.size();
        }
        const auto diffMs = Now() - began;
        Mark("kid capture", std::format("kid {:.1f} ms, snapshots+diff {:.1f} ms, forms {} changed {} keywords added {} created keywords {}",
                                kidMs, beforeMs + diffMs, after.size(), diff.forms.size(), added, diff.created.size()));
        if (previous) {
            // KID distributes on worker threads, so the same keywords can land on a form in a different order from
            // run to run; a form whose added and removed keywords differ only in order is counted separately.
            auto sorted = [](std::vector<KeywordKey> list) {
                std::sort(list.begin(), list.end());
                return list;
            };
            std::size_t mismatched = 0, orderOnly = 0;
            for (const auto& [id, lists] : diff.forms) {
                const auto it = previous->forms.find(id);
                if (it == previous->forms.end() || it->second != lists) {
                    mismatched += 1;
                    if (it != previous->forms.end() && sorted(it->second.first) == sorted(lists.first) &&
                        sorted(it->second.second) == sorted(lists.second)) {
                        orderOnly += 1;
                    }
                }
            }
            for (const auto& [id, lists] : previous->forms) {
                mismatched += diff.forms.contains(id) ? 0 : 1;
            }
            const bool equal = mismatched == 0 && previous->before == diff.before && previous->after == diff.after && previous->created == diff.created;
            Mark("kid verify", std::format("{}\tmismatched forms {} (order only {})\tbefore {} after {} created {}", equal ? "EQUAL" : "DIFFERENT", mismatched, orderOnly,
                                     previous->before == diff.before ? "same" : "differs", previous->after == diff.after ? "same" : "differs",
                                     previous->created == diff.created ? "same" : "differs"));
        } else {
            Mark("kid verify", "no stored diff for this key");
        }
        Mark("kid stored", std::format("{}\t{}", SaveDiff(path, diff) ? "ok" : "failed", path.filename().string()));
    }

    void RunKid(Callback callback, Msg* message, const std::vector<std::string>& listenerModules)
    {
        auto began = Now();
        std::error_code error;
        const auto directory = std::filesystem::path(settings.cacheDir).parent_path() / L"kid";
        std::filesystem::create_directories(directory, error);
        const auto path = directory / (KidKey(listenerModules) + L".bin");
        Mark("kid key ms", std::format("{:.1f}", Now() - began));
        KidDiff stored;
        const bool have = LoadDiff(path, stored);
        if (kidMode == 2 && have) {
            began = Now();
            const auto beforeHash = KeywordStateHash();
            const auto hashMs = Now() - began;
            if (beforeHash == stored.before) {
                began = Now();
                if (ApplyDiff(stored)) {
                    const auto applyMs = Now() - began;
                    began = Now();
                    const auto afterHash = KeywordStateHash();
                    Mark("kid replay", std::format("{}\tforms {} created {} hash {:.1f} ms apply {:.1f} ms check {:.1f} ms",
                                               afterHash == stored.after ? "MATCH" : "MISMATCH", stored.forms.size(), stored.created.size(), hashMs,
                                               applyMs, Now() - began));
                    return;
                }
                Mark("kid replay", "plan failed before any change; running KID");
            } else {
                Mark("kid replay", std::format("state before KID differs from the capture ({:.1f} ms); running KID", hashMs));
            }
        } else if (kidMode == 2) {
            Mark("kid replay", "no stored diff for this key; running KID");
        }
        CaptureKid(callback, message, path, have ? &stored : nullptr);
    }

    void Invoke(std::size_t index, Msg* message)
    {
        auto& slot = slots[index];
        const bool fromSkse = message->sender && std::strcmp(message->sender, "SKSE") == 0;
        if (fromSkse && IsJoinMessage(message->type)) {
            JoinDeferred(slot.module.c_str());
        }
        if (fromSkse && message->type == SKSE::MessagingInterface::kDataLoaded && settings.deferDataLoaded && slot.skse &&
            InList(slot.module, settings.deferParallel)) {
            {
                std::lock_guard lock(parallelMutex);
                parallelThreads.emplace_back([callback = slot.callback, module = slot.module, copy = *message]() mutable {
                    const auto began = Now();
                    Mark("parallel begin", module);
                    callback(&copy);
                    Mark("parallel end", std::format("{}\t{:.2f}", module, Now() - began));
                });
            }
            AfterDataLoadedListener();
            return;
        }
        // From sDeferFrom on, every later DataLoaded listener is deferred too, so the deferred ones keep their
        // relative order and none of them runs before one it used to follow.
        if (fromSkse && message->type == SKSE::MessagingInterface::kDataLoaded && !settings.deferFrom.empty() && settings.deferDataLoaded &&
            slot.module == settings.deferFrom) {
            deferTail = true;
        }
        // KID stays in place: its replay runs from this dispatch, and a deferred KID would run natively instead.
        if (fromSkse && message->type == SKSE::MessagingInterface::kDataLoaded && !(kidMode != 0 && slot.module == kidModule) &&
            (slot.defer || (slot.skse && settings.deferDataLoaded && InList(slot.module, settings.deferMain)) ||
                (deferTail && slot.skse && !InList(slot.module, settings.deferKeep)))) {
            const bool onMain = !slot.defer;
            {
                std::lock_guard lock(deferMutex);
                deferred.push_back({ slot.callback, slot.module, *message, onMain });
            }
            Mark("deferred", std::format("{}\t{}", slot.module, onMain ? "main" : "worker"));
            AfterDataLoadedListener();
            return;
        }
        const bool timed = settings.messageTiming;
        const auto began = timed ? Now() : 0.0;
        if (fromSkse && message->type == SKSE::MessagingInterface::kDataLoaded && kidMode != 0 && slot.module == kidModule) {
            std::vector<std::string> modules;
            {
                std::lock_guard lock(slotMutex);
                for (std::size_t i = 0; i < slotsUsed; ++i) {
                    if (std::find(modules.begin(), modules.end(), slots[i].module) == modules.end()) {
                        modules.push_back(slots[i].module);
                    }
                }
            }
            std::sort(modules.begin(), modules.end());
            RunKid(slot.callback, message, modules);
        } else {
            slot.callback(message);
        }
        if (timed) {
            const auto ms = Now() - began;
            if (fromSkse || ms >= 1.0) {
                const auto* name = MessageName(message->type);
                Mark("msg", std::format("{}\t{}\t{}\t{:.2f}", slot.module, message->sender ? message->sender : "-",
                                fromSkse && name ? std::string(name) : std::to_string(message->type), ms));
            }
        }
        if (fromSkse && message->type == SKSE::MessagingInterface::kDataLoaded) {
            AfterDataLoadedListener();
        }
    }

    template <std::size_t I>
    void Thunk(Msg* message)
    {
        Invoke(I, message);
    }

    template <std::size_t... I>
    constexpr std::array<Callback, sizeof...(I)> MakeThunks(std::index_sequence<I...>)
    {
        return { &Thunk<I>... };
    }
    constexpr auto thunks = MakeThunks(std::make_index_sequence<slotLimit>{});

    bool HookedRegister(std::uint32_t handle, const char* sender, void* callback)
    {
        if (!callback) {
            return originalRegister(handle, sender, callback);
        }
        const auto module = ModuleOf(callback);
        std::size_t index = slotLimit;
        {
            std::lock_guard lock(slotMutex);
            if (slotsUsed < slotLimit) {
                index = slotsUsed++;
                auto& slot = slots[index];
                slot.callback = reinterpret_cast<Callback>(callback);
                slot.module = module;
                slot.skse = !sender || std::strcmp(sender, "SKSE") == 0;
                slot.defer = slot.skse && settings.deferDataLoaded && InList(module, settings.deferModules);
            }
        }
        if (index == slotLimit) {
            Mark("listener unwrapped", module);
            return originalRegister(handle, sender, callback);
        }
        const bool ok = originalRegister(handle, sender, reinterpret_cast<void*>(thunks[index]));
        if (ok && slots[index].skse) {
            skseListeners.fetch_add(1);
        }
        Mark("listener", std::format("{}\t{}\t{}{}", index, module, sender ? sender : "*", slots[index].defer ? "\tdeferred" : ""));
        return ok;
    }

    bool InstallMessageTiming()
    {
        auto* raw = reinterpret_cast<RawMessaging*>(const_cast<SKSE::MessagingInterface*>(SKSE::GetMessagingInterface()));
        if (!raw || !raw->registerListener) {
            Mark("message timing", "no messaging interface");
            return false;
        }
        DWORD old = 0;
        if (!VirtualProtect(&raw->registerListener, sizeof(void*), PAGE_READWRITE, &old)) {
            Mark("message timing", "table not writable");
            return false;
        }
        originalRegister = raw->registerListener;
        raw->registerListener = &HookedRegister;
        VirtualProtect(&raw->registerListener, sizeof(void*), old, &old);
        Mark("message timing", "installed");
        return true;
    }

    // ---- markers: engine init and plugin files -------------------------------------------------------

    std::atomic<bool> menuReady{ false };

    using EngineInitFn = bool (*)();
    EngineInitFn originalEngineInit = nullptr;
    bool HookedEngineInit()
    {
        Mark("engine init begin");
        const bool result = originalEngineInit();
        Mark("engine init end");
        Flush();
        return result;
    }

    using FinishModeFn = void (*)(void*);
    FinishModeFn originalFinishMode = nullptr;
    void HookedFinishMode(void* accumulator)
    {
        Mark("shader mode table begin");
        originalFinishMode(accumulator);
        Mark("shader mode table end");
    }

    PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN originalCreateDeviceAndSwapChain = nullptr;
    HRESULT WINAPI HookedCreateDeviceAndSwapChain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
        const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swap, ID3D11Device** device,
        D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context)
    {
        Mark("D3D11CreateDeviceAndSwapChain begin", ModuleOf(_ReturnAddress()));
        const auto result = originalCreateDeviceAndSwapChain(adapter, type, software, flags, levels, count, sdk, desc, swap, device, level, context);
        Mark("D3D11CreateDeviceAndSwapChain end");
        return result;
    }

    using OpenTESFn = bool (*)(RE::TESFile*, RE::NiFile::OpenMode, bool);
    using CloseTESFn = bool (*)(RE::TESFile*, bool);
    OpenTESFn originalOpenTES = nullptr;
    CloseTESFn originalCloseTES = nullptr;

    bool HookedOpenTES(RE::TESFile* file, RE::NiFile::OpenMode mode, bool lock)
    {
        const bool result = originalOpenTES(file, mode, lock);
        if (!menuReady.load(std::memory_order_relaxed)) {
            Mark("esp open", std::format("{}\t{}", file ? file->GetFilename() : "?", result ? 1 : 0));
        }
        return result;
    }

    bool HookedCloseTES(RE::TESFile* file, bool force)
    {
        if (!menuReady.load(std::memory_order_relaxed)) {
            Mark("esp close", file ? file->GetFilename() : "?");
        }
        return originalCloseTES(file, force);
    }

    void InstallEngineMarks()
    {
        const auto version = REL::Module::get().version();
        const bool pinned = version == REL::Version(1, 6, 1170, 0);
        Mark("game version", version.string());
        if (settings.engineMarks) {
            Hook(Export(L"d3d11.dll", "D3D11CreateDeviceAndSwapChain"), &HookedCreateDeviceAndSwapChain, &originalCreateDeviceAndSwapChain,
                "D3D11CreateDeviceAndSwapChain");
            // Address Library IDs of the engine's application init and its shader mode table build. The IDs
            // were checked against the 1.6.1170 runtime; other runtimes skip these two marks.
            if (pinned) {
                Hook(reinterpret_cast<void*>(REL::Relocation<std::uintptr_t>{ REL::ID(36547) }.address()), &HookedEngineInit,
                    &originalEngineInit, "engine init");
                Hook(reinterpret_cast<void*>(REL::Relocation<std::uintptr_t>{ REL::ID(105624) }.address()), &HookedFinishMode,
                    &originalFinishMode, "shader mode table");
            }
        }
        if (settings.fileMarks) {
            Hook(reinterpret_cast<void*>(REL::Relocation<std::uintptr_t>{ RELOCATION_ID(13855, 13931) }.address()), &HookedOpenTES,
                &originalOpenTES, "TESFile::OpenTES");
            Hook(reinterpret_cast<void*>(REL::Relocation<std::uintptr_t>{ RELOCATION_ID(13857, 13933) }.address()), &HookedCloseTES,
                &originalCloseTES, "TESFile::CloseTES");
        }
    }

    // ---- iIniCache / bCwdCache: profile-string and working-directory caches ----------------------------------------
    // Under a mod manager's virtual file system every GetPrivateProfileStringA call re-resolves and re-reads the
    // INI through the VFS hooks, and the game and plugins read thousands of settings one call at a time during
    // startup; GetCurrentDirectoryW goes through the VFS too. Until the main menu is ready, an INI given by
    // absolute path is read once, parsed with the profile API's rules and answered from memory. Anything the
    // parser does not reproduce for certain (a byte-order mark, a repeated section, a repeated key, a non-ASCII
    // name, a missing file, a null section or key, a buffer under 2 characters, a relative path) goes to the real
    // API. Any profile write drops the whole cache. Mode 2 answers from the real API and counts every call whose
    // cached answer would have differed.

    struct IniFile
    {
        bool cacheable = false;
        // lower-case section -> lower-case key -> value; a key seen twice in a section maps to nullopt
        std::unordered_map<std::string, std::unordered_map<std::string, std::optional<std::string>>> sections;
    };

    int iniMode = 0;
    bool cwdCache = false;
    std::atomic<bool> iniWindowOpen{ true };
    std::mutex iniMutex;
    std::unordered_map<std::string, IniFile> iniFiles;
    std::atomic<std::uint64_t> iniCalls{ 0 }, iniServed{ 0 }, iniFallbacks{ 0 }, iniMismatches{ 0 }, iniWrites{ 0 }, iniQpc{ 0 };
    std::atomic<std::uint64_t> cwdCalls{ 0 }, cwdServed{ 0 };

    std::string LowerAscii(std::string_view text, bool& ascii)
    {
        std::string out(text);
        for (auto& c : out) {
            const auto u = static_cast<unsigned char>(c);
            if (u >= 0x80) {
                ascii = false;
            }
            if (u >= 'A' && u <= 'Z') {
                c = static_cast<char>(u + 32);
            }
        }
        return out;
    }

    std::string_view Trim(std::string_view text)
    {
        const auto blank = [](char c) { return c == ' ' || c == '\t'; };
        while (!text.empty() && blank(text.front())) {
            text.remove_prefix(1);
        }
        while (!text.empty() && (blank(text.back()) || text.back() == '\r')) {
            text.remove_suffix(1);
        }
        return text;
    }

    IniFile ParseIni(const std::string& path)
    {
        IniFile file;
        const auto handle = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return file;
        }
        std::string bytes;
        LARGE_INTEGER size{};
        if (GetFileSizeEx(handle, &size) && size.QuadPart < (16 << 20)) {
            bytes.resize(static_cast<std::size_t>(size.QuadPart));
            DWORD read = 0;
            if (!bytes.empty() && (!ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())) {
                CloseHandle(handle);
                return file;
            }
        } else {
            CloseHandle(handle);
            return file;
        }
        CloseHandle(handle);
        if (bytes.size() >= 2 && (static_cast<unsigned char>(bytes[0]) >= 0xEF || bytes.find('\0') != std::string::npos)) {
            return file;
        }
        bool ascii = true;
        std::unordered_map<std::string, std::optional<std::string>>* current = nullptr;
        std::size_t at = 0;
        while (at < bytes.size()) {
            auto end = bytes.find('\n', at);
            if (end == std::string::npos) {
                end = bytes.size();
            }
            const auto line = Trim(std::string_view(bytes).substr(at, end - at));
            at = end + 1;
            if (line.empty()) {
                continue;
            }
            if (line.front() == '[') {
                const auto close = line.find(']');
                if (close == std::string_view::npos) {
                    return IniFile{};
                }
                auto name = LowerAscii(Trim(line.substr(1, close - 1)), ascii);
                if (file.sections.contains(name)) {
                    return IniFile{};
                }
                current = &file.sections[name];
                continue;
            }
            const auto equals = line.find('=');
            if (!current || equals == std::string_view::npos) {
                continue;
            }
            auto key = LowerAscii(Trim(line.substr(0, equals)), ascii);
            auto value = Trim(line.substr(equals + 1));
            if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
                value = value.substr(1, value.size() - 2);
            }
            const auto [it, added] = current->try_emplace(std::move(key), std::string(value));
            if (!added) {
                it->second.reset();
            }
        }
        if (!ascii) {
            return IniFile{};
        }
        file.cacheable = true;
        return file;
    }

    // The cached answer, or nullopt when the real API must answer.
    // Why a call went to the real API: 0 null argument or tiny buffer, 1 after the menu, 2 bare file name (the
    // API looks in the Windows directory), 3 non-ASCII name, 4 file not cacheable, 5 key repeated in its section.
    std::array<std::atomic<std::uint64_t>, 6> iniFallbackWhy{};
    std::unordered_map<std::string, std::uint64_t> iniUncacheableFiles;

    std::optional<std::string> CachedProfileString(LPCSTR app, LPCSTR key, LPCSTR def, DWORD size, LPCSTR path)
    {
        auto fallback = [](int why) -> std::optional<std::string> {
            iniFallbackWhy[why].fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        };
        if (!app || !key || !path || size < 2) {
            return fallback(0);
        }
        if (!iniWindowOpen.load(std::memory_order_relaxed)) {
            return fallback(1);
        }
        const std::string_view file(path);
        if (file.find_first_of("\\/") == std::string_view::npos) {
            return fallback(2);
        }
        // A path with a directory part resolves against the working directory, as the API does; the full path is
        // the cache key and the file is read through the same relative name.
        char full[MAX_PATH * 2]{};
        const auto length = GetFullPathNameA(path, static_cast<DWORD>(std::size(full)), full, nullptr);
        if (length == 0 || length >= std::size(full)) {
            return fallback(0);
        }
        bool ascii = true;
        const auto fileKey = LowerAscii(std::string_view(full, length), ascii);
        const auto section = LowerAscii(Trim(app), ascii);
        const auto name = LowerAscii(Trim(key), ascii);
        if (!ascii) {
            return fallback(3);
        }
        std::lock_guard lock(iniMutex);
        auto it = iniFiles.find(fileKey);
        if (it == iniFiles.end()) {
            it = iniFiles.emplace(fileKey, ParseIni(std::string(full, length))).first;
        }
        if (!it->second.cacheable) {
            iniUncacheableFiles[fileKey] += 1;
            return fallback(4);
        }
        std::string answer;
        const auto s = it->second.sections.find(section);
        const auto k = s == it->second.sections.end() ? decltype(s->second.end()){} : s->second.find(name);
        if (s != it->second.sections.end() && k != s->second.end()) {
            if (!k->second) {
                return fallback(5);
            }
            answer = *k->second;
        } else {
            // The API drops trailing blanks from the default but keeps leading ones.
            std::string_view fallback = def ? std::string_view(def) : std::string_view();
            while (!fallback.empty() && (fallback.back() == ' ' || fallback.back() == '\t')) {
                fallback.remove_suffix(1);
            }
            answer = std::string(fallback);
        }
        if (answer.size() > size - 1) {
            answer.resize(size - 1);
        }
        return answer;
    }

    // The VFS's hook may call back into the export; a nested call goes straight to the original.
    thread_local int iniDepth = 0;

    using GetProfileStringAFn = DWORD(WINAPI*)(LPCSTR, LPCSTR, LPCSTR, LPSTR, DWORD, LPCSTR);
    GetProfileStringAFn originalGetProfileStringA = nullptr;
    DWORD WINAPI HookedGetProfileStringA(LPCSTR app, LPCSTR key, LPCSTR def, LPSTR out, DWORD size, LPCSTR path)
    {
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        if (iniDepth > 0) {
            return originalGetProfileStringA(app, key, def, out, size, path);
        }
        iniCalls.fetch_add(1, std::memory_order_relaxed);
        DWORD result = 0;
        const auto cached = iniMode != 0 ? CachedProfileString(app, key, def, size, path) : std::nullopt;
        if (cached && iniMode == 1) {
            std::memcpy(out, cached->data(), cached->size());
            out[cached->size()] = '\0';
            result = static_cast<DWORD>(cached->size());
            iniServed.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++iniDepth;
            result = originalGetProfileStringA(app, key, def, out, size, path);
            --iniDepth;
            if (cached) {
                if (result != cached->size() || std::memcmp(out, cached->data(), cached->size()) != 0) {
                    if (iniMismatches.fetch_add(1, std::memory_order_relaxed) < 20) {
                        Mark("ini mismatch", std::format("{}\t[{}] {}\tapi '{}'\tcache '{}'", path, app, key, std::string_view(out, result), *cached));
                    }
                }
            } else {
                iniFallbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        QueryPerformanceCounter(&t1);
        iniQpc.fetch_add(static_cast<std::uint64_t>(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
        return result;
    }

    void DropIniCache()
    {
        iniWrites.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(iniMutex);
        iniFiles.clear();
    }

    using WriteProfileStringAFn = BOOL(WINAPI*)(LPCSTR, LPCSTR, LPCSTR, LPCSTR);
    using WriteProfileStringWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR);
    using WriteProfileSectionAFn = BOOL(WINAPI*)(LPCSTR, LPCSTR, LPCSTR);
    using WriteProfileSectionWFn = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, LPCWSTR);
    WriteProfileStringAFn originalWriteProfileStringA = nullptr;
    WriteProfileStringWFn originalWriteProfileStringW = nullptr;
    WriteProfileSectionAFn originalWriteProfileSectionA = nullptr;
    WriteProfileSectionWFn originalWriteProfileSectionW = nullptr;
    BOOL WINAPI HookedWriteProfileStringA(LPCSTR a, LPCSTR k, LPCSTR v, LPCSTR f)
    {
        DropIniCache();
        const auto r = originalWriteProfileStringA(a, k, v, f);
        DropIniCache();
        return r;
    }
    BOOL WINAPI HookedWriteProfileStringW(LPCWSTR a, LPCWSTR k, LPCWSTR v, LPCWSTR f)
    {
        DropIniCache();
        const auto r = originalWriteProfileStringW(a, k, v, f);
        DropIniCache();
        return r;
    }
    BOOL WINAPI HookedWriteProfileSectionA(LPCSTR a, LPCSTR s, LPCSTR f)
    {
        DropIniCache();
        const auto r = originalWriteProfileSectionA(a, s, f);
        DropIniCache();
        return r;
    }
    BOOL WINAPI HookedWriteProfileSectionW(LPCWSTR a, LPCWSTR s, LPCWSTR f)
    {
        DropIniCache();
        const auto r = originalWriteProfileSectionW(a, s, f);
        DropIniCache();
        return r;
    }

    // The working directory only changes through SetCurrentDirectory, which drops the cached copy.
    std::mutex cwdMutex;
    std::wstring cwdValue;
    bool cwdValid = false;
    using GetCwdWFn = DWORD(WINAPI*)(DWORD, LPWSTR);
    using SetCwdWFn = BOOL(WINAPI*)(LPCWSTR);
    using SetCwdAFn = BOOL(WINAPI*)(LPCSTR);
    GetCwdWFn originalGetCwdW = nullptr;
    SetCwdWFn originalSetCwdW = nullptr;
    SetCwdAFn originalSetCwdA = nullptr;

    // The VFS's own GetCurrentDirectoryW and SetCurrentDirectory hooks call back into these exports, so no lock is
    // held across a call to the original and a nested call on the same thread goes straight to the original.
    thread_local int cwdDepth = 0;

    DWORD WINAPI HookedGetCwdW(DWORD size, LPWSTR out)
    {
        if (cwdDepth > 0) {
            return originalGetCwdW(size, out);
        }
        cwdCalls.fetch_add(1, std::memory_order_relaxed);
        std::wstring value;
        bool have = false;
        {
            std::lock_guard lock(cwdMutex);
            if (cwdValid) {
                value = cwdValue;
                have = true;
            }
        }
        if (!have) {
            wchar_t buffer[MAX_PATH * 4]{};
            ++cwdDepth;
            const auto n = originalGetCwdW(static_cast<DWORD>(std::size(buffer)), buffer);
            --cwdDepth;
            if (n == 0 || n >= std::size(buffer)) {
                ++cwdDepth;
                const auto r = originalGetCwdW(size, out);
                --cwdDepth;
                return r;
            }
            value.assign(buffer, n);
            std::lock_guard lock(cwdMutex);
            cwdValue = value;
            cwdValid = true;
        }
        const auto n = static_cast<DWORD>(value.size());
        cwdServed.fetch_add(1, std::memory_order_relaxed);
        if (!out || size <= n) {
            return n + 1;
        }
        std::memcpy(out, value.data(), n * sizeof(wchar_t));
        out[n] = L'\0';
        return n;
    }

    BOOL WINAPI HookedSetCwdW(LPCWSTR path)
    {
        {
            std::lock_guard lock(cwdMutex);
            cwdValid = false;
        }
        ++cwdDepth;
        const auto r = originalSetCwdW(path);
        --cwdDepth;
        std::lock_guard lock(cwdMutex);
        cwdValid = false;
        return r;
    }

    BOOL WINAPI HookedSetCwdA(LPCSTR path)
    {
        {
            std::lock_guard lock(cwdMutex);
            cwdValid = false;
        }
        ++cwdDepth;
        const auto r = originalSetCwdA(path);
        --cwdDepth;
        std::lock_guard lock(cwdMutex);
        cwdValid = false;
        return r;
    }

    void LogIniSummary(const char* when)
    {
        {
            std::lock_guard lock(iniMutex);
            std::vector<std::pair<std::uint64_t, std::string>> top;
            for (const auto& [file, count] : iniUncacheableFiles) {
                top.emplace_back(count, file);
            }
            std::sort(top.rbegin(), top.rend());
            for (std::size_t i = 0; i < top.size() && i < 8; ++i) {
                Mark("ini uncacheable", std::format("{}\t{}", top[i].first, top[i].second));
            }
        }
        Mark("ini fallbacks", std::format("args {} late {} bare {} nonascii {} file {} repeated {}", iniFallbackWhy[0].load(), iniFallbackWhy[1].load(),
                                  iniFallbackWhy[2].load(), iniFallbackWhy[3].load(), iniFallbackWhy[4].load(), iniFallbackWhy[5].load()));
        const auto ms = static_cast<double>(iniQpc.load()) * 1000.0 / static_cast<double>(qpcFrequency.QuadPart);
        Mark("ini cache", std::format("{}\tmode {} calls {} served {} fallbacks {} mismatches {} writes {} files {} ms {:.1f}\tcwd calls {} served {}",
                              when, iniMode, iniCalls.load(), iniServed.load(), iniFallbacks.load(), iniMismatches.load(), iniWrites.load(),
                              iniFiles.size(), ms, cwdCalls.load(), cwdServed.load()));
    }

    void InstallIniHooks()
    {
        if (iniMode != 0) {
            Hook(Export(L"kernel32.dll", "GetPrivateProfileStringA"), &HookedGetProfileStringA, &originalGetProfileStringA, "GetPrivateProfileStringA");
            Hook(Export(L"kernel32.dll", "WritePrivateProfileStringA"), &HookedWriteProfileStringA, &originalWriteProfileStringA, "WritePrivateProfileStringA");
            Hook(Export(L"kernel32.dll", "WritePrivateProfileStringW"), &HookedWriteProfileStringW, &originalWriteProfileStringW, "WritePrivateProfileStringW");
            Hook(Export(L"kernel32.dll", "WritePrivateProfileSectionA"), &HookedWriteProfileSectionA, &originalWriteProfileSectionA, "WritePrivateProfileSectionA");
            Hook(Export(L"kernel32.dll", "WritePrivateProfileSectionW"), &HookedWriteProfileSectionW, &originalWriteProfileSectionW, "WritePrivateProfileSectionW");
        }
        if (cwdCache) {
            Hook(Export(L"kernelbase.dll", "GetCurrentDirectoryW"), &HookedGetCwdW, &originalGetCwdW, "GetCurrentDirectoryW");
            Hook(Export(L"kernelbase.dll", "SetCurrentDirectoryW"), &HookedSetCwdW, &originalSetCwdW, "SetCurrentDirectoryW");
            Hook(Export(L"kernelbase.dll", "SetCurrentDirectoryA"), &HookedSetCwdA, &originalSetCwdA, "SetCurrentDirectoryA");
        }
    }

    // ---- iAttrCache: file attribute cache ---------------------------------------------------------------
    // Under the VFS every attribute query (does this file exist, what are its times and size) is re-resolved
    // through the overlay, and startup asks hundreds of thousands of them, many for the same paths. Until the main
    // menu is ready, NtQueryAttributesFile, NtQueryFullAttributesFile, GetFileAttributesW and GetFileAttributesExW
    // answers (failures included) are kept per path. Any open that can write, create or delete, and any
    // NtSetInformationFile that renames, deletes or changes times or size, drops the whole cache and marks that
    // path and its directory as never cached again. Mode 2 asks the real API every time and counts answers that
    // would have differed; a difference only in the last-access time is counted apart.

    struct AttrAnswer
    {
        NTSTATUS status = 0;
        DWORD error = 0;
        std::array<std::uint8_t, 56> data{};
    };

    int attrMode = 0;
    std::atomic<bool> attrWindowOpen{ true };
    std::mutex attrMutex;
    std::unordered_map<std::wstring, AttrAnswer> attrCache;
    // Every cache key by its form-independent path (see CorePath), so a write to one file drops only the answers
    // that name it or its directory.
    std::unordered_multimap<std::wstring, std::wstring> attrByCore;
    std::unordered_set<std::wstring> attrNever;
    std::atomic<std::uint64_t> attrCalls{ 0 }, attrServed{ 0 }, attrMismatch{ 0 }, attrAccessOnly{ 0 }, attrDrops{ 0 }, attrSkipped{ 0 };
    std::atomic<std::uint64_t> attrFullDrops{ 0 }, attrPathDrops{ 0 }, attrErrorless{ 0 };
    // Per key tag: b NtQueryAttributesFile, f NtQueryFullAttributesFile, w GetFileAttributesW, x GetFileAttributesExW.
    std::array<std::atomic<std::uint64_t>, 4> attrTagServed{}, attrTagMismatch{}, attrTagCalls{};
    thread_local int attrDepth = 0;

    int TagIndex(wchar_t tag)
    {
        switch (tag) {
        case L'b': return 0;
        case L'f': return 1;
        case L'w': return 2;
        default: return 3;
        }
    }

    std::wstring LowerPath(std::wstring_view text)
    {
        std::wstring out(text);
        for (auto& c : out) {
            c = static_cast<wchar_t>(std::towlower(c));
        }
        return out;
    }

    std::wstring ParentOf(const std::wstring& path)
    {
        const auto slash = path.find_last_of(L"\\/");
        return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
    }

    // One spelling for the NT form (\??\c:\x), the Win32 form (c:\x), the long-path form (\\?\c:\x) and a
    // Win32 full path built from an NT one (c:\??\c:\x), lower case and without a trailing separator.
    std::wstring CorePath(std::wstring_view path)
    {
        auto out = LowerPath(path);
        for (;;) {
            if (out.size() >= 6 && out[1] == L':' && (out.compare(2, 4, L"\\??\\") == 0 || out.compare(2, 4, L"\\\\?\\") == 0)) {
                out.erase(0, 6);
            } else if (out.starts_with(L"\\??\\") || out.starts_with(L"\\\\?\\")) {
                out.erase(0, 4);
            } else {
                break;
            }
        }
        while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) {
            out.pop_back();
        }
        for (auto& c : out) {
            if (c == L'/') {
                c = L'\\';
            }
        }
        return out;
    }

    void ForgetCore(const std::wstring& core)
    {
        const auto [first, last] = attrByCore.equal_range(core);
        for (auto it = first; it != last; ++it) {
            attrCache.erase(it->second);
        }
        attrByCore.erase(first, last);
    }

    // `whole` clears everything: a delete or rename can change what any path below it answers, and a handle-based
    // change does not say which path it touched. Otherwise only the path and its directory are dropped. Either
    // way the path and its directory are never cached again.
    void DropAttrCache(std::wstring_view path, bool whole)
    {
        attrDrops.fetch_add(1, std::memory_order_relaxed);
        (whole || path.empty() ? attrFullDrops : attrPathDrops).fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(attrMutex);
        if (whole || path.empty()) {
            attrCache.clear();
            attrByCore.clear();
        }
        if (!path.empty()) {
            auto core = CorePath(path);
            auto parent = ParentOf(core);
            if (!whole) {
                ForgetCore(core);
                ForgetCore(parent);
            }
            attrNever.insert(std::move(parent));
            attrNever.insert(std::move(core));
        }
    }

    bool AttrCacheable(const std::wstring& core)
    {
        return !attrNever.contains(core) && !attrNever.contains(ParentOf(core));
    }

    // Looks up or fills one answer. `real` performs the call and fills an AttrAnswer; `size` is how many bytes of
    // the answer the caller receives. Returns the answer to hand back.
    std::string Narrow(std::wstring_view text)
    {
        std::string out(text.size() * 3 + 1, '\0');
        const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
        out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return out;
    }

    // `accessAt` is the offset of the last-access time in the answer bytes, or -1 when there is none.
    template <class Real, class Failed>
    AttrAnswer AttrLookup(std::wstring key, std::size_t size, int accessAt, Real&& real, Failed&& failed)
    {
        attrCalls.fetch_add(1, std::memory_order_relaxed);
        const int tag = TagIndex(key.empty() ? L'?' : key.front());
        attrTagCalls[tag].fetch_add(1, std::memory_order_relaxed);
        if (attrDepth > 0 || attrMode == 0 || !attrWindowOpen.load(std::memory_order_relaxed)) {
            AttrAnswer answer;
            ++attrDepth;
            real(answer);
            --attrDepth;
            attrSkipped.fetch_add(1, std::memory_order_relaxed);
            return answer;
        }
        std::optional<AttrAnswer> cached;
        auto core = CorePath(std::wstring_view(key).substr(1));
        {
            std::lock_guard lock(attrMutex);
            if (!AttrCacheable(core)) {
                key.clear();
            } else if (const auto it = attrCache.find(key); it != attrCache.end()) {
                cached = it->second;
            }
        }
        if (cached && attrMode == 1) {
            attrServed.fetch_add(1, std::memory_order_relaxed);
            attrTagServed[tag].fetch_add(1, std::memory_order_relaxed);
            return *cached;
        }
        AttrAnswer answer;
        ++attrDepth;
        real(answer);
        --attrDepth;
        if (cached) {
            if (cached->status != answer.status || cached->error != answer.error ||
                std::memcmp(cached->data.data(), answer.data.data(), size) != 0) {
                auto a = cached->data, b = answer.data;
                if (accessAt >= 0) {
                    std::memset(a.data() + accessAt, 0, 8);
                    std::memset(b.data() + accessAt, 0, 8);
                }
                if (accessAt >= 0 && cached->status == answer.status && cached->error == answer.error && std::memcmp(a.data(), b.data(), size) == 0) {
                    attrAccessOnly.fetch_add(1, std::memory_order_relaxed);
                } else if (attrTagMismatch[tag].fetch_add(1, std::memory_order_relaxed), attrMismatch.fetch_add(1, std::memory_order_relaxed) < 20) {
                    Mark("attr mismatch", std::format("{}\tstatus {:x}/{:x} error {}/{}", Narrow(key),
                                              static_cast<std::uint32_t>(cached->status), static_cast<std::uint32_t>(answer.status), cached->error, answer.error));
                }
            }
        } else if (!key.empty() && answer.status == 0 && answer.error == 0 && failed(answer)) {
            // A failure that left no error code was seen to be followed by the same failure with
            // ERROR_PATH_NOT_FOUND, so its error is not a stable answer.
            attrErrorless.fetch_add(1, std::memory_order_relaxed);
        } else if (!key.empty()) {
            std::lock_guard lock(attrMutex);
            if (AttrCacheable(core) && attrCache.emplace(key, answer).second) {
                attrByCore.emplace(std::move(core), std::move(key));
            }
        }
        return answer;
    }

    struct UnicodeString
    {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };

    struct ObjectAttributes
    {
        ULONG Length;
        HANDLE RootDirectory;
        UnicodeString* ObjectName;
        ULONG Attributes;
        PVOID SecurityDescriptor;
        PVOID SecurityQualityOfService;
    };

    // Only a full NT path with no root handle names the same file every time; anything else goes straight through.
    std::optional<std::wstring> NtKey(const ObjectAttributes* attributes, wchar_t tag)
    {
        if (!attributes || attributes->RootDirectory || !attributes->ObjectName || !attributes->ObjectName->Buffer) {
            return std::nullopt;
        }
        const std::wstring_view name(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t));
        // \Device\ names are left alone: a write through the \??\ spelling could not find and drop them.
        if (!name.starts_with(L"\\??\\")) {
            return std::nullopt;
        }
        auto key = (attributes->Attributes & 0x40) ? LowerPath(name) : std::wstring(name);  // 0x40: OBJ_CASE_INSENSITIVE
        key.insert(key.begin(), tag);
        return key;
    }

    using NtQueryAttributesFn = NTSTATUS(NTAPI*)(const ObjectAttributes*, void*);
    NtQueryAttributesFn originalNtQueryAttributes = nullptr, originalNtQueryFullAttributes = nullptr;

    NTSTATUS NTAPI HookedNtQueryAttributes(const ObjectAttributes* attributes, void* info)
    {
        const auto key = attrMode != 0 ? NtKey(attributes, L'b') : std::nullopt;
        if (!key || !info) {
            return originalNtQueryAttributes(attributes, info);
        }
        const auto answer = AttrLookup(*key, 40, 8, [&](AttrAnswer& a) {
            a.status = originalNtQueryAttributes(attributes, a.data.data());
        }, [](const AttrAnswer&) { return false; });
        if (answer.status >= 0) {
            std::memcpy(info, answer.data.data(), 40);
        }
        return answer.status;
    }

    NTSTATUS NTAPI HookedNtQueryFullAttributes(const ObjectAttributes* attributes, void* info)
    {
        const auto key = attrMode != 0 ? NtKey(attributes, L'f') : std::nullopt;
        if (!key || !info) {
            return originalNtQueryFullAttributes(attributes, info);
        }
        const auto answer = AttrLookup(*key, 56, 8, [&](AttrAnswer& a) {
            a.status = originalNtQueryFullAttributes(attributes, a.data.data());
        }, [](const AttrAnswer&) { return false; });
        if (answer.status >= 0) {
            std::memcpy(info, answer.data.data(), 56);
        }
        return answer.status;
    }

    std::optional<std::wstring> Win32Key(LPCWSTR path, wchar_t tag)
    {
        if (!path || !*path) {
            return std::nullopt;
        }
        // An NT-prefixed name handed to the Win32 API answered success once and path-not-found later for the
        // same string under the mod manager's virtual file system, so such names always go to the real API.
        if (std::wstring_view(path).starts_with(L"\\??\\")) {
            return std::nullopt;
        }
        wchar_t full[MAX_PATH * 2]{};
        const auto length = GetFullPathNameW(path, static_cast<DWORD>(std::size(full)), full, nullptr);
        if (length == 0 || length >= std::size(full)) {
            return std::nullopt;
        }
        auto key = LowerPath(std::wstring_view(full, length));
        key.insert(key.begin(), tag);
        return key;
    }

    using GetAttrWFn = DWORD(WINAPI*)(LPCWSTR);
    using GetAttrExWFn = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
    GetAttrWFn originalGetAttrW = nullptr;
    GetAttrExWFn originalGetAttrExW = nullptr;

    DWORD WINAPI HookedGetAttrW(LPCWSTR path)
    {
        const auto key = attrMode != 0 ? Win32Key(path, L'w') : std::nullopt;
        if (!key) {
            return originalGetAttrW(path);
        }
        const auto answer = AttrLookup(*key, 4, -1, [&](AttrAnswer& a) {
            const DWORD r = originalGetAttrW(path);
            std::memcpy(a.data.data(), &r, 4);
            a.error = r == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
        }, [](const AttrAnswer& a) { DWORD r = 0; std::memcpy(&r, a.data.data(), 4); return r == INVALID_FILE_ATTRIBUTES; });
        DWORD r = 0;
        std::memcpy(&r, answer.data.data(), 4);
        if (r == INVALID_FILE_ATTRIBUTES) {
            SetLastError(answer.error);
        }
        return r;
    }

    BOOL WINAPI HookedGetAttrExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID info)
    {
        const auto key = attrMode != 0 && level == GetFileExInfoStandard && info ? Win32Key(path, L'x') : std::nullopt;
        if (!key) {
            return originalGetAttrExW(path, level, info);
        }
        // data[0..35]: WIN32_FILE_ATTRIBUTE_DATA; the BOOL result is kept in `status`.
        const auto answer = AttrLookup(*key, sizeof(WIN32_FILE_ATTRIBUTE_DATA), 12, [&](AttrAnswer& a) {
            WIN32_FILE_ATTRIBUTE_DATA d{};
            const BOOL r = originalGetAttrExW(path, level, &d);
            a.status = r;
            a.error = r ? 0 : GetLastError();
            std::memcpy(a.data.data(), &d, sizeof(d));
        }, [](const AttrAnswer& a) { return a.status == 0; });
        if (answer.status) {
            std::memcpy(info, answer.data.data(), sizeof(WIN32_FILE_ATTRIBUTE_DATA));
        } else {
            SetLastError(answer.error);
        }
        return static_cast<BOOL>(answer.status);
    }

    // Invalidation: opens that can write, create or delete, and information changes that rename, delete or touch
    // times or size.
    using NtCreateFileFn = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, const ObjectAttributes*, void*, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    using NtOpenFileFn = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, const ObjectAttributes*, void*, ULONG, ULONG);
    using NtSetInformationFileFn = NTSTATUS(NTAPI*)(HANDLE, void*, PVOID, ULONG, ULONG);
    NtCreateFileFn originalNtCreateFile = nullptr;
    NtOpenFileFn originalNtOpenFile = nullptr;
    NtSetInformationFileFn originalNtSetInformationFile = nullptr;

    constexpr ACCESS_MASK writeAccess = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE | WRITE_DAC |
                                        WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED;

    std::wstring_view NameOf(const ObjectAttributes* attributes)
    {
        if (!attributes || !attributes->ObjectName || !attributes->ObjectName->Buffer) {
            return {};
        }
        return { attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t) };
    }

    // ---- iBsaBuffered: archives through the file cache ------------------------------------------------------
    // iBsaBuffered=1 logs how archives are opened; 2 drops FILE_NO_INTERMEDIATE_BUFFERING from read-only archive
    // opens, so their reads go through the system file cache: the bytes read are the same, but a later load (or
    // the next launch) can find them in memory instead of on a slow drive.
    std::atomic<std::uint64_t> bsaOpens{ 0 }, bsaUnbuffered{ 0 }, bsaStripped{ 0 };

    bool IsArchive(std::wstring_view name)
    {
        if (name.size() < 4) {
            return false;
        }
        const auto tail = name.substr(name.size() - 4);
        return (tail[0] == L'.') && (tail[1] | 0x20) == L'b' && (tail[2] | 0x20) == L's' && (tail[3] | 0x20) == L'a';
    }

    NTSTATUS NTAPI HookedNtCreateFile(PHANDLE handle, ACCESS_MASK access, const ObjectAttributes* attributes, void* io, PLARGE_INTEGER size,
        ULONG fileAttributes, ULONG share, ULONG disposition, ULONG options, PVOID ea, ULONG eaLength)
    {
        // 0x8 = FILE_NO_INTERMEDIATE_BUFFERING
        if (settings.bsaBuffered != 0 && IsArchive(NameOf(attributes))) {
            const auto n = bsaOpens.fetch_add(1, std::memory_order_relaxed);
            if (options & 0x8) {
                bsaUnbuffered.fetch_add(1, std::memory_order_relaxed);
            }
            if (n < 3) {
                Mark("bsa open", std::format("{}\taccess {:x} options {:x} disposition {}", Narrow(NameOf(attributes)), access, options, disposition));
            }
            if (settings.bsaBuffered == 2 && (options & 0x8) && !(access & writeAccess) && disposition == 1) {
                options &= ~0x8UL;
                bsaStripped.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // 1 = FILE_OPEN; 0x1000 = FILE_DELETE_ON_CLOSE
        if (attrMode != 0 && ((access & writeAccess) || disposition != 1 || (options & 0x1000))) {
            DropAttrCache(NameOf(attributes), (access & (DELETE | GENERIC_ALL | MAXIMUM_ALLOWED)) || (options & 0x1000) || attributes == nullptr || attributes->RootDirectory);
        }
        return originalNtCreateFile(handle, access, attributes, io, size, fileAttributes, share, disposition, options, ea, eaLength);
    }

    NTSTATUS NTAPI HookedNtOpenFile(PHANDLE handle, ACCESS_MASK access, const ObjectAttributes* attributes, void* io, ULONG share, ULONG options)
    {
        if (attrMode != 0 && ((access & writeAccess) || (options & 0x1000))) {
            DropAttrCache(NameOf(attributes), (access & (DELETE | GENERIC_ALL | MAXIMUM_ALLOWED)) || (options & 0x1000) || attributes == nullptr || attributes->RootDirectory);
        }
        return originalNtOpenFile(handle, access, attributes, io, share, options);
    }

    // ---- iFilePositionCache: file position cache ---------------------------------------------------------------
    // Plugin and save reads go through the C runtime's fseek/ftell, which ask the kernel for the file position on
    // every call (NtQueryInformationFile, FilePositionInformation) and set it again even when it would not move.
    // For synchronous handles the position only changes through these calls and through reads and writes, so
    // it is tracked per handle from the kernel's own answers: a position query is answered from the tracked
    // value and a set to the position the file is already at returns at once. Tracking starts at a handle's
    // first position query or set, only for handles opened for synchronous I/O, and ends at close, at any
    // asynchronous or failed read or write, and at any other kind of call this code does not follow.
    // Mode 2 always asks the kernel and counts answers the tracked value would have got wrong.
    // Mode 3 also defers a set to a new position: the next read or write on the handle carries that position as
    // its explicit offset, which on a synchronous handle reads from there and leaves the position at its end,
    // as the separate set and read would. A pending position is set for real before any other call on the
    // handle that this code passes on (other information classes, asynchronous or end-of-file writes), and
    // after a failed read or write, so the kernel never acts on a stale position.

    struct IoStatus
    {
        union
        {
            NTSTATUS status;
            PVOID pointer;
        };
        ULONG_PTR information;
    };
    using NtQueryInformationFileFn = NTSTATUS(NTAPI*)(HANDLE, IoStatus*, PVOID, ULONG, ULONG);
    using NtReadWriteFileFn = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, IoStatus*, PVOID, ULONG, PLARGE_INTEGER, PULONG);
    using NtCloseFn = NTSTATUS(NTAPI*)(HANDLE);
    NtQueryInformationFileFn originalNtQueryInformationFile = nullptr;
    NtReadWriteFileFn originalNtReadFile = nullptr;
    NtReadWriteFileFn originalNtWriteFile = nullptr;
    NtCloseFn originalNtClose = nullptr;
    int seekMode = 0;
    SRWLOCK seekLock = SRWLOCK_INIT;
    std::unordered_map<HANDLE, LONGLONG> seekPositions;
    std::unordered_set<HANDLE> seekAsync;
    std::unordered_set<HANDLE> seekPending;
    std::atomic<std::size_t> seekPendingCount{ 0 };
    std::atomic<std::uint64_t> seekSetsDeferred{ 0 }, seekReadsPositioned{ 0 }, seekFlushes{ 0 };
    std::atomic<std::uint64_t> seekQueries{ 0 }, seekQueriesServed{ 0 }, seekSets{ 0 }, seekSetsSkipped{ 0 }, seekMismatches{ 0 },
        seekTracked{ 0 }, seekDropped{ 0 };
    std::atomic<std::size_t> seekCount{ 0 };
    constexpr ULONG filePositionClass = 14;
    constexpr ULONG fileModeClass = 16;

    std::optional<LONGLONG> SeekTracked(HANDLE handle)
    {
        if (seekCount.load(std::memory_order_relaxed) == 0) {
            return std::nullopt;
        }
        AcquireSRWLockShared(&seekLock);
        const auto it = seekPositions.find(handle);
        std::optional<LONGLONG> result;
        if (it != seekPositions.end()) {
            result = it->second;
        }
        ReleaseSRWLockShared(&seekLock);
        return result;
    }

    void SeekForget(HANDLE handle)
    {
        if (seekCount.load(std::memory_order_relaxed) == 0) {
            return;
        }
        AcquireSRWLockExclusive(&seekLock);
        if (seekPositions.erase(handle)) {
            seekCount = seekPositions.size();
            ++seekDropped;
        }
        seekAsync.erase(handle);
        if (seekPending.erase(handle)) {
            seekPendingCount = seekPending.size();
        }
        ReleaseSRWLockExclusive(&seekLock);
    }

    bool SeekIsPending(HANDLE handle)
    {
        if (seekPendingCount.load(std::memory_order_relaxed) == 0) {
            return false;
        }
        AcquireSRWLockShared(&seekLock);
        const bool pending = seekPending.contains(handle);
        ReleaseSRWLockShared(&seekLock);
        return pending;
    }

    bool SeekTakePending(HANDLE handle)
    {
        if (seekPendingCount.load(std::memory_order_relaxed) == 0) {
            return false;
        }
        AcquireSRWLockExclusive(&seekLock);
        const bool pending = seekPending.erase(handle) != 0;
        seekPendingCount = seekPending.size();
        ReleaseSRWLockExclusive(&seekLock);
        return pending;
    }

    // Sets a deferred position for real; on failure the handle is no longer tracked.
    void SeekFlush(HANDLE handle)
    {
        if (!SeekTakePending(handle)) {
            return;
        }
        ++seekFlushes;
        const auto position = SeekTracked(handle);
        if (!position) {
            return;
        }
        IoStatus io{};
        LONGLONG value = *position;
        if (originalNtSetInformationFile(handle, &io, &value, sizeof(value), filePositionClass) < 0) {
            SeekForget(handle);
        }
    }

    // Starts or updates tracking from a position the kernel reported or accepted. A handle not opened for
    // synchronous I/O has no kernel-maintained position, so it is remembered as untracked.
    void SeekLearn(HANDLE handle, LONGLONG position)
    {
        AcquireSRWLockShared(&seekLock);
        const bool known = seekPositions.contains(handle), async = seekAsync.contains(handle);
        ReleaseSRWLockShared(&seekLock);
        if (async) {
            return;
        }
        bool sync = true;
        if (!known) {
            IoStatus io{};
            ULONG mode = 0;
            sync = originalNtQueryInformationFile(handle, &io, &mode, sizeof(mode), fileModeClass) >= 0 && (mode & 0x30) != 0;
        }
        AcquireSRWLockExclusive(&seekLock);
        if (sync) {
            if (!known) {
                ++seekTracked;
            }
            seekPositions[handle] = position;
        } else {
            seekAsync.insert(handle);
        }
        seekCount = seekPositions.size();
        ReleaseSRWLockExclusive(&seekLock);
    }

    NTSTATUS NTAPI HookedNtQueryInformationFile(HANDLE handle, IoStatus* io, PVOID info, ULONG length, ULONG infoClass)
    {
        if (infoClass != filePositionClass || length < sizeof(LONGLONG) || !io || !info) {
            SeekFlush(handle);
            return originalNtQueryInformationFile(handle, io, info, length, infoClass);
        }
        ++seekQueries;
        const auto tracked = SeekTracked(handle);
        if (tracked) {
            ++seekQueriesServed;
        }
        if (tracked && seekMode != 2) {
            std::memcpy(info, &*tracked, sizeof(LONGLONG));
            io->status = 0;
            io->information = sizeof(LONGLONG);
            return 0;
        }
        const auto status = originalNtQueryInformationFile(handle, io, info, length, infoClass);
        if (status >= 0) {
            LONGLONG real = 0;
            std::memcpy(&real, info, sizeof(real));
            if (tracked && *tracked != real) {
                ++seekMismatches;
            }
            SeekLearn(handle, real);
        } else {
            SeekForget(handle);
        }
        return status;
    }

    // Called from the NtSetInformationFile hook for FilePositionInformation; nullopt means "call the kernel".
    std::optional<NTSTATUS> SeekSet(HANDLE handle, IoStatus* io, PVOID info, ULONG length)
    {
        if (length < sizeof(LONGLONG) || !io || !info) {
            return std::nullopt;
        }
        ++seekSets;
        LONGLONG want = 0;
        std::memcpy(&want, info, sizeof(want));
        const auto tracked = SeekTracked(handle);
        if (tracked && *tracked == want) {
            ++seekSetsSkipped;
        }
        if (tracked && *tracked == want && seekMode != 2) {
            io->status = 0;
            io->information = 0;
            return NTSTATUS{ 0 };
        }
        if (tracked && seekMode == 3) {
            AcquireSRWLockExclusive(&seekLock);
            const auto it = seekPositions.find(handle);
            const bool still = it != seekPositions.end();
            if (still) {
                it->second = want;
                seekPending.insert(handle);
                seekPendingCount = seekPending.size();
            }
            ReleaseSRWLockExclusive(&seekLock);
            if (still) {
                ++seekSetsDeferred;
                io->status = 0;
                io->information = 0;
                return NTSTATUS{ 0 };
            }
        }
        return std::nullopt;
    }

    void SeekSetDone(HANDLE handle, PVOID info, NTSTATUS status)
    {
        if (status >= 0) {
            LONGLONG now = 0;
            std::memcpy(&now, info, sizeof(now));
            SeekLearn(handle, now);
        } else {
            SeekForget(handle);
        }
    }

    // A synchronous read or write moves the position to its end: from the given offset, or from the current
    // position when none is given (or FILE_USE_FILE_POINTER_POSITION). Anything else stops tracking.
    // Appending writes are not modelled; mode 2 showed no position they left wrong.
    NTSTATUS SeekReadWrite(bool read, NtReadWriteFileFn real, HANDLE handle, HANDLE event, PVOID apc, PVOID context, IoStatus* io, PVOID buffer,
        ULONG length, PLARGE_INTEGER offset, PULONG key)
    {
        const auto tracked = SeekTracked(handle);
        LARGE_INTEGER substitute{};
        bool positioned = false;
        if (tracked && SeekIsPending(handle)) {
            const bool current = !offset || (offset->HighPart == -1 && offset->LowPart == 0xFFFFFFFE);
            // Writes take the deferred position for real first: on a handle opened for appending, an explicit
            // offset would not mean what the position does.
            if (!read || event || apc || !io || (offset && offset->QuadPart == -1)) {
                SeekFlush(handle);
            } else if (current) {
                SeekTakePending(handle);
                substitute.QuadPart = *tracked;
                offset = &substitute;
                positioned = true;
                ++seekReadsPositioned;
            } else {
                SeekTakePending(handle);
            }
        }
        const auto status = real(handle, event, apc, context, io, buffer, length, offset, key);
        if (!tracked) {
            return status;
        }
        if (status != 0 || event || apc || !io) {
            if (positioned) {
                IoStatus setIo{};
                LONGLONG value = substitute.QuadPart;
                originalNtSetInformationFile(handle, &setIo, &value, sizeof(value), filePositionClass);
            }
            SeekForget(handle);
            return status;
        }
        const LONGLONG start = (offset && offset->QuadPart >= 0) ? offset->QuadPart : *tracked;
        AcquireSRWLockExclusive(&seekLock);
        if (const auto it = seekPositions.find(handle); it != seekPositions.end()) {
            it->second = start + static_cast<LONGLONG>(io->information);
        }
        ReleaseSRWLockExclusive(&seekLock);
        return status;
    }

    NTSTATUS NTAPI HookedNtReadFile(HANDLE handle, HANDLE event, PVOID apc, PVOID context, IoStatus* io, PVOID buffer, ULONG length,
        PLARGE_INTEGER offset, PULONG key)
    {
        return SeekReadWrite(true, originalNtReadFile, handle, event, apc, context, io, buffer, length, offset, key);
    }

    NTSTATUS NTAPI HookedNtWriteFile(HANDLE handle, HANDLE event, PVOID apc, PVOID context, IoStatus* io, PVOID buffer, ULONG length,
        PLARGE_INTEGER offset, PULONG key)
    {
        return SeekReadWrite(false, originalNtWriteFile, handle, event, apc, context, io, buffer, length, offset, key);
    }

    // Scatter/gather I/O is not followed: a deferred position is set first and the handle is dropped.
    using NtScatterFn = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, IoStatus*, PVOID, ULONG, PLARGE_INTEGER, PULONG);
    NtScatterFn originalNtReadScatter = nullptr;
    NtScatterFn originalNtWriteGather = nullptr;

    NTSTATUS NTAPI HookedNtReadScatter(HANDLE handle, HANDLE event, PVOID apc, PVOID context, IoStatus* io, PVOID segments, ULONG length,
        PLARGE_INTEGER offset, PULONG key)
    {
        SeekFlush(handle);
        SeekForget(handle);
        return originalNtReadScatter(handle, event, apc, context, io, segments, length, offset, key);
    }

    NTSTATUS NTAPI HookedNtWriteGather(HANDLE handle, HANDLE event, PVOID apc, PVOID context, IoStatus* io, PVOID segments, ULONG length,
        PLARGE_INTEGER offset, PULONG key)
    {
        SeekFlush(handle);
        SeekForget(handle);
        return originalNtWriteGather(handle, event, apc, context, io, segments, length, offset, key);
    }

    NTSTATUS NTAPI HookedNtClose(HANDLE handle)
    {
        SeekForget(handle);
        return originalNtClose(handle);
    }

    void LogSeekSummary(const char* when)
    {
        if (!seekMode) {
            return;
        }
        Mark("file positions", std::format("{}\tmode {} queries {} served {} sets {} skipped {} deferred {} positioned {} flushes {} mismatches {} tracked {} dropped {} live {}",
                                   when, seekMode, seekQueries.load(), seekQueriesServed.load(), seekSets.load(), seekSetsSkipped.load(),
                                   seekSetsDeferred.load(), seekReadsPositioned.load(), seekFlushes.load(), seekMismatches.load(), seekTracked.load(),
                                   seekDropped.load(), seekCount.load()));
        Flush();
    }

    NTSTATUS NTAPI HookedNtSetInformationFile(HANDLE handle, void* io, PVOID info, ULONG length, ULONG infoClass)
    {
        if (seekMode == 3 && infoClass != filePositionClass) {
            SeekFlush(handle);
        }
        if (infoClass == filePositionClass && seekMode != 0) {
            if (const auto skipped = SeekSet(handle, static_cast<IoStatus*>(io), info, length)) {
                return *skipped;
            }
            const auto status = originalNtSetInformationFile(handle, io, info, length, infoClass);
            if (length >= sizeof(LONGLONG) && info) {
                SeekSetDone(handle, info, status);
            }
            return status;
        }
        // Basic 4, Rename 10, Link 11, Disposition 13, Allocation 19, EndOfFile 20, DispositionEx 64, RenameEx 65
        switch (infoClass) {
        case 4: case 10: case 11: case 13: case 19: case 20: case 64: case 65:
            if (attrMode != 0) {
                DropAttrCache({}, true);
            }
            break;
        default:
            break;
        }
        return originalNtSetInformationFile(handle, io, info, length, infoClass);
    }

    void LogAttrSummary(const char* when)
    {
        Mark("attr cache", std::format("{}\tmode {} calls {} served {} skipped {} mismatches {} access-time only {} drops {} (whole {} path {}) errorless {} entries {} never {}",
                               when, attrMode, attrCalls.load(), attrServed.load(), attrSkipped.load(), attrMismatch.load(), attrAccessOnly.load(), attrDrops.load(),
                               attrFullDrops.load(), attrPathDrops.load(), attrErrorless.load(), attrCache.size(), attrNever.size()));
        const char* tags = "bfwx";
        for (int i = 0; i < 4; ++i) {
            Mark("attr tag", std::format("{}\t{}\tcalls {} served {} mismatches {}", when, tags[i], attrTagCalls[i].load(), attrTagServed[i].load(), attrTagMismatch[i].load()));
        }
    }

    void InstallSeekHooks()
    {
        if (seekMode == 0) {
            return;
        }
        Hook(Export(L"ntdll.dll", "NtQueryInformationFile"), &HookedNtQueryInformationFile, &originalNtQueryInformationFile, "NtQueryInformationFile");
        Hook(Export(L"ntdll.dll", "NtReadFile"), &HookedNtReadFile, &originalNtReadFile, "NtReadFile");
        Hook(Export(L"ntdll.dll", "NtWriteFile"), &HookedNtWriteFile, &originalNtWriteFile, "NtWriteFile");
        Hook(Export(L"ntdll.dll", "NtClose"), &HookedNtClose, &originalNtClose, "NtClose");
        if (seekMode == 3) {
            Hook(Export(L"ntdll.dll", "NtReadFileScatter"), &HookedNtReadScatter, &originalNtReadScatter, "NtReadFileScatter");
            Hook(Export(L"ntdll.dll", "NtWriteFileGather"), &HookedNtWriteGather, &originalNtWriteGather, "NtWriteFileGather");
        }
        if (attrMode == 0) {
            Hook(Export(L"ntdll.dll", "NtSetInformationFile"), &HookedNtSetInformationFile, &originalNtSetInformationFile, "NtSetInformationFile");
        }
    }

    void InstallAttrHooks()
    {
        if (attrMode == 0) {
            if (settings.bsaBuffered != 0) {
                Hook(Export(L"ntdll.dll", "NtCreateFile"), &HookedNtCreateFile, &originalNtCreateFile, "NtCreateFile");
            }
            return;
        }
        Hook(Export(L"ntdll.dll", "NtQueryAttributesFile"), &HookedNtQueryAttributes, &originalNtQueryAttributes, "NtQueryAttributesFile");
        Hook(Export(L"ntdll.dll", "NtQueryFullAttributesFile"), &HookedNtQueryFullAttributes, &originalNtQueryFullAttributes, "NtQueryFullAttributesFile");
        Hook(Export(L"ntdll.dll", "NtCreateFile"), &HookedNtCreateFile, &originalNtCreateFile, "NtCreateFile");
        Hook(Export(L"ntdll.dll", "NtOpenFile"), &HookedNtOpenFile, &originalNtOpenFile, "NtOpenFile");
        Hook(Export(L"ntdll.dll", "NtSetInformationFile"), &HookedNtSetInformationFile, &originalNtSetInformationFile, "NtSetInformationFile");
        Hook(Export(L"kernelbase.dll", "GetFileAttributesW"), &HookedGetAttrW, &originalGetAttrW, "GetFileAttributesW");
        Hook(Export(L"kernelbase.dll", "GetFileAttributesExW"), &HookedGetAttrExW, &originalGetAttrExW, "GetFileAttributesExW");
    }

    // ---- iLargeRefIndex: large-reference list removal ---------------------------------------------------------
    // Initialising an exterior reference removes its form ID from the worldspace's two cell -> form ID array maps
    // (the full and the filtered large-reference data) by walking every array of both maps. With a large modlist
    // that is a full scan per reference, quadratic over the data load. The fast path keeps, per worldspace, an
    // index from form ID to the map slots whose arrays hold it, and applies the game's exact in-array removal to
    // those arrays only.
    // A worldspace record read from each plugin that overrides it merges more large-reference data into the
    // maps, interleaved with reference initialisation, and reallocates arrays as it goes. The worldspace's record
    // load and init are wrapped (vtable slots) to bump a per-worldspace generation; an index is trusted only at the
    // generation it was built at, with both tables the same shape, before DataLoaded, and after two calls in a row
    // saw that state. Before touching an indexed slot the slot must still hold the same array, otherwise the
    // index is dropped and the game's scan runs. Mode 2 also scans everything afterwards and counts any form ID
    // left behind.

    struct LargeRefEntry
    {
        std::uint64_t key;
        std::uint32_t* value;
        void* next;
    };
    static_assert(sizeof(LargeRefEntry) == 0x18);

    struct LargeRefMapShape
    {
        const void* entries = nullptr;
        std::uint32_t capacity = 0;
        std::uint32_t free = 0;
        bool operator==(const LargeRefMapShape&) const = default;
    };

    LargeRefMapShape ShapeOf(const std::byte* map)
    {
        return { *reinterpret_cast<void* const*>(map + 0x28), *reinterpret_cast<const std::uint32_t*>(map + 0x0C),
            *reinterpret_cast<const std::uint32_t*>(map + 0x10) };
    }

    LargeRefEntry* EntriesOf(const std::byte* map) { return *reinterpret_cast<LargeRefEntry* const*>(map + 0x28); }

    template <class F>
    void ForEachArray(const std::byte* map, F&& f)
    {
        auto* entries = EntriesOf(map);
        if (!entries) {
            return;
        }
        const auto capacity = *reinterpret_cast<const std::uint32_t*>(map + 0x0C);
        for (std::uint32_t i = 0; i < capacity; ++i) {
            if (entries[i].next && entries[i].value) {
                f(i, entries[i].value);
            }
        }
    }

    // The game's removal, kept exactly: a match is overwritten by the current last live slot, that slot is
    // zeroed and the live bound shrinks, and the stored count in the first word is left as it was.
    void RemoveFromArray(std::uint32_t* array, std::uint32_t id)
    {
        std::uint32_t last = array[0];
        for (std::uint32_t i = 0; i < last; ++i) {
            if (array[i + 1] == id) {
                array[i + 1] = array[last];
                array[last] = 0;
                --last;
                --i;
            }
        }
    }

    struct LargeRefSlotState
    {
        const std::uint32_t* array = nullptr;
        std::uint32_t count = 0;
    };

    struct LargeRefIndex
    {
        bool valid = false;
        std::uint64_t generation = 0;  // bumped whenever the worldspace loads or initialises its record
        std::uint64_t seen = 0;        // the generation the index was last brought up to date at
        LargeRefMapShape shapes[2];
        std::vector<LargeRefSlotState> state[2];                                // per table slot, as last seen
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> slots[2];  // form ID -> slots that may hold it
    };

    int largeRefMode = 0;
    std::mutex largeRefMutex;
    std::unordered_map<const void*, LargeRefIndex> largeRefIndexes;
    std::atomic<std::uint64_t> largeRefCalls{ 0 }, largeRefFast{ 0 }, largeRefRebuilds{ 0 }, largeRefLeftovers{ 0 }, largeRefRefreshes{ 0 };
    std::atomic<std::uint64_t> largeRefQpc{ 0 }, largeRefRebuildQpc{ 0 }, largeRefLateCalls{ 0 }, largeRefLateQpc{ 0 }, largeRefSlotsReindexed{ 0 };
    std::atomic<bool> largeRefLate{ false };

    using LargeRefRemoveFn = void (*)(std::byte*, std::uint32_t);
    LargeRefRemoveFn originalLargeRefRemove = nullptr;

    constexpr int largeRefOffsets[2] = { 0x60, 0x00 };  // the filtered map first, then the full one, as the game does

    void IndexSlot(LargeRefIndex& index, int m, std::uint32_t slot, const std::uint32_t* array)
    {
        for (std::uint32_t i = 0; i < array[0]; ++i) {
            auto& list = index.slots[m][array[i + 1]];
            if (std::find(list.begin(), list.end(), slot) == list.end()) {
                list.push_back(slot);
            }
        }
    }

    // Brings the index up to date. The slot lists only ever over-cover: a slot that lost a form ID stays listed
    // (removing from it again is a no-op), and every slot whose array pointer or count changed since the last look
    // has its current form IDs added.
    void RefreshIndex(const std::byte* data, LargeRefIndex& index)
    {
        for (int m = 0; m < 2; ++m) {
            const auto* map = data + largeRefOffsets[m];
            const auto shape = ShapeOf(map);
            const auto* entries = EntriesOf(map);
            // An insert or erase can move entries between slots, which the per-slot comparison below catches;
            // only a new table (rehash) needs the index started over.
            const bool full = !index.valid || index.shapes[m].entries != shape.entries || index.shapes[m].capacity != shape.capacity;
            index.shapes[m] = shape;
            if (full) {
                index.slots[m].clear();
                index.state[m].assign(entries ? shape.capacity : 0, {});
                largeRefRebuilds.fetch_add(1, std::memory_order_relaxed);
            }
            for (std::uint32_t i = 0; i < index.state[m].size(); ++i) {
                const auto* array = entries[i].next ? entries[i].value : nullptr;
                const LargeRefSlotState now{ array, array ? array[0] : 0 };
                auto& was = index.state[m][i];
                if (!full && was.array == now.array && was.count == now.count) {
                    continue;
                }
                was = now;
                if (array) {
                    IndexSlot(index, m, i, array);
                    largeRefSlotsReindexed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        index.valid = true;
        index.seen = index.generation;
    }

    void RemoveIndexed(std::byte* data, LargeRefIndex& index, std::uint32_t id)
    {
        for (int m = 0; m < 2; ++m) {
            const auto it = index.slots[m].find(id);
            if (it == index.slots[m].end()) {
                continue;
            }
            auto* entries = EntriesOf(data + largeRefOffsets[m]);
            for (const auto slot : it->second) {
                if (entries[slot].next && entries[slot].value) {
                    RemoveFromArray(entries[slot].value, id);
                }
            }
            index.slots[m].erase(it);
        }
    }

    std::uint64_t CountLeft(const std::byte* data, std::uint32_t id)
    {
        std::uint64_t left = 0;
        for (const auto offset : largeRefOffsets) {
            ForEachArray(data + offset, [&](std::uint32_t, std::uint32_t* array) {
                for (std::uint32_t i = 0; i < array[0]; ++i) {
                    left += array[i + 1] == id ? 1 : 0;
                }
            });
        }
        return left;
    }

    void HookedLargeRefRemove(std::byte* data, std::uint32_t id)
    {
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        largeRefCalls.fetch_add(1, std::memory_order_relaxed);
        const bool late = largeRefLate.load(std::memory_order_relaxed);
        if (largeRefMode != 0 && !late) {
            std::lock_guard lock(largeRefMutex);
            auto& index = largeRefIndexes[data];
            if (!index.valid || index.seen != index.generation || !(index.shapes[0] == ShapeOf(data + largeRefOffsets[0])) ||
                !(index.shapes[1] == ShapeOf(data + largeRefOffsets[1]))) {
                LARGE_INTEGER b0{}, b1{};
                QueryPerformanceCounter(&b0);
                RefreshIndex(data, index);
                QueryPerformanceCounter(&b1);
                largeRefRefreshes.fetch_add(1, std::memory_order_relaxed);
                largeRefRebuildQpc.fetch_add(static_cast<std::uint64_t>(b1.QuadPart - b0.QuadPart), std::memory_order_relaxed);
            }
            RemoveIndexed(data, index, id);
            largeRefFast.fetch_add(1, std::memory_order_relaxed);
            if (largeRefMode == 2) {
                largeRefLeftovers.fetch_add(CountLeft(data, id), std::memory_order_relaxed);
            }
        } else {
            originalLargeRefRemove(data, id);
        }
        QueryPerformanceCounter(&t1);
        const auto spent = static_cast<std::uint64_t>(t1.QuadPart - t0.QuadPart);
        largeRefQpc.fetch_add(spent, std::memory_order_relaxed);
        if (late) {
            largeRefLateCalls.fetch_add(1, std::memory_order_relaxed);
            largeRefLateQpc.fetch_add(spent, std::memory_order_relaxed);
        }
    }

    std::atomic<std::uint64_t> worldEvents{ 0 };

    void BumpWorld(RE::TESWorldSpace* world)
    {
        worldEvents.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(largeRefMutex);
        auto& index = largeRefIndexes[reinterpret_cast<std::byte*>(world) + 0x250];
        index.generation += 1;
    }

    using WorldLoadFn = bool (*)(RE::TESWorldSpace*, RE::TESFile*);
    using WorldInitFn = void (*)(RE::TESWorldSpace*);
    WorldLoadFn originalWorldLoad = nullptr, originalWorldLoadPartial = nullptr;
    WorldInitFn originalWorldInit = nullptr, originalWorldClear = nullptr;

    bool WorldLoad(RE::TESWorldSpace* world, RE::TESFile* file)
    {
        BumpWorld(world);
        const bool result = originalWorldLoad(world, file);
        BumpWorld(world);
        return result;
    }

    bool WorldLoadPartial(RE::TESWorldSpace* world, RE::TESFile* file)
    {
        BumpWorld(world);
        const bool result = originalWorldLoadPartial(world, file);
        BumpWorld(world);
        return result;
    }

    void WorldInit(RE::TESWorldSpace* world)
    {
        BumpWorld(world);
        originalWorldInit(world);
        BumpWorld(world);
    }

    void WorldClear(RE::TESWorldSpace* world)
    {
        BumpWorld(world);
        originalWorldClear(world);
        BumpWorld(world);
    }

    void LogLargeRefSummary(const char* when)
    {
        const auto ms = [](std::uint64_t qpc) { return static_cast<double>(qpc) * 1000.0 / static_cast<double>(qpcFrequency.QuadPart); };
        Mark("large refs", std::format("{}\tmode {} world events {} calls {} ms {:.1f} fast {} refreshes {} full {} slots reindexed {} refresh ms {:.1f} leftovers {} late calls {} late ms {:.1f}",
                               when, largeRefMode, worldEvents.load(), largeRefCalls.load(), ms(largeRefQpc.load()), largeRefFast.load(), largeRefRefreshes.load(),
                               largeRefRebuilds.load(), largeRefSlotsReindexed.load(), ms(largeRefRebuildQpc.load()), largeRefLeftovers.load(),
                               largeRefLateCalls.load(), ms(largeRefLateQpc.load())));
    }

    void InstallLargeRefHook()
    {
        if (REL::Module::get().version() != REL::Version(1, 6, 1170, 0)) {
            Mark("large refs", "build not pinned, hook skipped");
            return;
        }
        // Address Library 18216: the engine's removal of a form ID from a worldspace's large-reference maps. The
        // table layout below was verified on 1.6.1170 only, hence the version pin above.
        auto* target = reinterpret_cast<std::uint8_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(18216) }.address());
        // Slots of TESForm: 05 ClearData, 06 Load, 07 LoadPartial, 13 InitItemImpl.
        REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_TESWorldSpace[0] };
        originalWorldClear = reinterpret_cast<WorldInitFn>(vtable.write_vfunc(0x05, &WorldClear));
        originalWorldLoad = reinterpret_cast<WorldLoadFn>(vtable.write_vfunc(0x06, &WorldLoad));
        originalWorldLoadPartial = reinterpret_cast<WorldLoadFn>(vtable.write_vfunc(0x07, &WorldLoadPartial));
        originalWorldInit = reinterpret_cast<WorldInitFn>(vtable.write_vfunc(0x13, &WorldInit));
        Mark("large refs", "worldspace record hooks installed");
        Hook(reinterpret_cast<void*>(target), &HookedLargeRefRemove, &originalLargeRefRemove, "LargeRefRemove");
    }

    // ---- iFileArrayIndex: indexed file-array interning ------------------------------------------------------
    // Every form keeps the list of plugins that define or override it as a pointer to a shared, interned file
    // array. Two engine functions (Address Library 14580: intern a list; 14569: intern a list plus one file)
    // find an existing equal array by walking the global list of interned arrays one by one, so each new
    // override costs a scan of every distinct plugin combination seen so far; with thousands of plugins that
    // is seconds of data load. A content hash index answers the same question: an equal array, the first in
    // list order, or a miss, which goes to the engine function so allocation and the append stay the engine's.
    // The index follows the list by its size and last entry and is rebuilt when either moved unexpectedly.
    // Mode 2 runs the engine function on every call and counts answers the index would have got wrong.

    struct FileArray
    {
        RE::TESFile** data;
        std::uint32_t size;
    };
    using InternFn = FileArray* (*)(RE::TESFile**, std::uint32_t);
    using InternOneFn = FileArray* (*)(FileArray*, RE::TESFile*);
    InternFn originalIntern = nullptr;
    InternOneFn originalInternOne = nullptr;
    FileArray*** internData = nullptr;
    std::uint32_t* internSize = nullptr;
    int fileIndexMode = 0;
    std::recursive_mutex fileIndexLock;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> fileIndex;
    std::uint32_t fileIndexed = 0;
    FileArray* fileIndexLast = nullptr;
    std::uint64_t fileCalls = 0, fileHits = 0, fileMisses = 0, fileContained = 0, fileRebuilds = 0, fileMismatches = 0;
    LONGLONG fileQpc = 0;

    std::uint64_t FileListHash(RE::TESFile* const* data, std::uint32_t size, RE::TESFile* extra)
    {
        std::uint64_t h = 0xcbf29ce484222325ULL ^ (size + (extra ? 1u : 0u));
        for (std::uint32_t i = 0; i < size; ++i) {
            h = (h ^ reinterpret_cast<std::uintptr_t>(data[i])) * 0x100000001b3ULL;
        }
        if (extra) {
            h = (h ^ reinterpret_cast<std::uintptr_t>(extra)) * 0x100000001b3ULL;
        }
        return h;
    }

    void SyncFileIndex()
    {
        const auto size = *internSize;
        auto* const* data = *internData;
        if (size < fileIndexed || (fileIndexed && data[fileIndexed - 1] != fileIndexLast)) {
            fileIndex.clear();
            fileIndexed = 0;
            ++fileRebuilds;
        }
        for (auto i = fileIndexed; i < size; ++i) {
            fileIndex[FileListHash(data[i]->data, data[i]->size, nullptr)].push_back(i);
        }
        fileIndexed = size;
        fileIndexLast = size ? data[size - 1] : nullptr;
    }

    FileArray* FindFileArray(RE::TESFile* const* files, std::uint32_t count, RE::TESFile* extra)
    {
        const auto it = fileIndex.find(FileListHash(files, count, extra));
        if (it == fileIndex.end()) {
            return nullptr;
        }
        const auto want = count + (extra ? 1u : 0u);
        auto* const* data = *internData;
        for (const auto i : it->second) {
            auto* candidate = data[i];
            if (candidate->size != want || (count && std::memcmp(candidate->data, files, count * sizeof(RE::TESFile*)) != 0) ||
                (extra && candidate->data[count] != extra)) {
                continue;
            }
            return candidate;
        }
        return nullptr;
    }

    // In mode 2 a wrong answer is a hit the engine did not return, or a miss where the engine found an array
    // that was already in the list before the call.
    FileArray* ResolveFileArray(FileArray* hit, const std::function<FileArray*()>& engine)
    {
        if (fileIndexMode == 2) {
            const auto before = *internSize;
            auto* real = engine();
            bool known = false;
            for (std::uint32_t i = 0; i < before && !hit; ++i) {
                if ((*internData)[i] == real) {
                    known = true;
                    break;
                }
            }
            if ((hit && hit != real) || (!hit && known)) {
                ++fileMismatches;
            }
            SyncFileIndex();
            return real;
        }
        if (hit) {
            ++fileHits;
            return hit;
        }
        ++fileMisses;
        auto* real = engine();
        SyncFileIndex();
        return real;
    }

    FileArray* HookedIntern(RE::TESFile** files, std::uint32_t count)
    {
        LARGE_INTEGER began{}, ended{};
        QueryPerformanceCounter(&began);
        std::lock_guard guard{ fileIndexLock };
        ++fileCalls;
        SyncFileIndex();
        auto* result = ResolveFileArray(FindFileArray(files, count, nullptr), [&] { return originalIntern(files, count); });
        QueryPerformanceCounter(&ended);
        fileQpc += ended.QuadPart - began.QuadPart;
        return result;
    }

    FileArray* HookedInternOne(FileArray* array, RE::TESFile* file)
    {
        for (std::uint32_t i = 0; i < array->size; ++i) {
            if (array->data[i] == file) {
                ++fileContained;
                return originalInternOne(array, file);
            }
        }
        LARGE_INTEGER began{}, ended{};
        QueryPerformanceCounter(&began);
        std::lock_guard guard{ fileIndexLock };
        ++fileCalls;
        SyncFileIndex();
        auto* result = ResolveFileArray(FindFileArray(array->data, array->size, file), [&] { return originalInternOne(array, file); });
        QueryPerformanceCounter(&ended);
        fileQpc += ended.QuadPart - began.QuadPart;
        return result;
    }

    void LogFileIndexSummary(const char* when)
    {
        if (!fileIndexMode || !internSize) {
            return;
        }
        std::lock_guard guard{ fileIndexLock };
        Mark("file arrays", std::format("{}\tmode {} calls {} hits {} misses {} contained {} rebuilds {} mismatches {} list {} hook {:.1f} ms", when,
                                fileIndexMode, fileCalls, fileHits, fileMisses, fileContained, fileRebuilds, fileMismatches, *internSize,
                                1000.0 * static_cast<double>(fileQpc) / static_cast<double>(qpcFrequency.QuadPart)));
        Flush();
    }

    void InstallFileIndexHooks()
    {
        if (!fileIndexMode) {
            return;
        }
        if (REL::Module::get().version() != REL::Version(1, 6, 1170, 0)) {
            Mark("file arrays", "build not pinned, hook skipped");
            fileIndexMode = 0;
            return;
        }
        auto* intern = reinterpret_cast<std::uint8_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(14580) }.address());
        auto* internOne = reinterpret_cast<std::uint8_t*>(REL::Relocation<std::uintptr_t>{ REL::ID(14569) }.address());
        // Address Library 400500 and 400502: the global list of interned file arrays (data pointer) and its size.
        const auto data1 = REL::Relocation<std::uintptr_t>{ REL::ID(400500) }.address();
        const auto size1 = REL::Relocation<std::uintptr_t>{ REL::ID(400502) }.address();
        if (!data1 || size1 != data1 + 0x10) {
            Mark("file arrays", "list not found, hook skipped");
            fileIndexMode = 0;
            return;
        }
        internData = reinterpret_cast<FileArray***>(data1);
        internSize = reinterpret_cast<std::uint32_t*>(size1);
        Mark("file arrays", std::format("list size {}", *internSize));
        Hook(intern, &HookedIntern, &originalIntern, "FileArrayIntern");
        Hook(internOne, &HookedInternOne, &originalInternOne, "FileArrayInternOne");
    }

    // ---- iDynamicCastCache: dynamic_cast cache ----------------------------------------------------------------
    // The runtime's dynamic_cast walks the object's class hierarchy descriptor and compares type names on every
    // call; form construction casts every record this way. The result is fixed by the object's complete type
    // (its vtable pointer at the given delta), the source and target types: either null or the input pointer
    // moved by a constant. Those are cached, for the game's own classes only (vtable and both type descriptors
    // inside the game image, which never unloads). Reference casts that fail throw and are never cached.
    // Mode 2 runs the runtime cast on every call and counts results the cache would have got wrong.

    using RtDynamicCastFn = PVOID(__cdecl*)(PVOID, LONG, PVOID, PVOID, BOOL);
    RtDynamicCastFn originalRtDynamicCast = nullptr;
    int castMode = 0;
    std::uintptr_t gameBegin = 0, gameEnd = 0;
    constexpr std::ptrdiff_t castFailed = PTRDIFF_MIN;

    struct CastKey
    {
        const void* vtable;
        const void* source;
        const void* target;
        LONG delta;
        bool operator==(const CastKey&) const = default;
    };
    struct CastKeyHash
    {
        std::size_t operator()(const CastKey& k) const noexcept
        {
            auto h = reinterpret_cast<std::uintptr_t>(k.vtable) * 0x9E3779B97F4A7C15ULL;
            h ^= reinterpret_cast<std::uintptr_t>(k.source) + 0x632BE59BD9B4E019ULL + (h << 6) + (h >> 2);
            h ^= reinterpret_cast<std::uintptr_t>(k.target) + 0x8CB92BA72F3D8DD7ULL + (h << 6) + (h >> 2);
            return static_cast<std::size_t>(h ^ static_cast<std::uint32_t>(k.delta));
        }
    };
    SRWLOCK castLock = SRWLOCK_INIT;
    std::unordered_map<CastKey, std::ptrdiff_t, CastKeyHash> castCache;
    std::atomic<std::uint64_t> castCalls{ 0 }, castHits{ 0 }, castMismatches{ 0 };

    bool InGame(const void* p)
    {
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        return a >= gameBegin && a < gameEnd;
    }

    // The runtime reads the vtable pointer under an exception handler and turns a bad object into its own
    // exception; a read that faults here leaves the call to the runtime.
    const void* ReadVtable(PVOID object, LONG delta)
    {
        __try {
            return *reinterpret_cast<void* const*>(static_cast<char*>(object) + delta);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    PVOID __cdecl HookedRtDynamicCast(PVOID object, LONG delta, PVOID source, PVOID target, BOOL reference)
    {
        if (!object || !InGame(source) || !InGame(target)) {
            return originalRtDynamicCast(object, delta, source, target, reference);
        }
        const auto* vtable = ReadVtable(object, delta);
        if (!vtable || !InGame(vtable)) {
            return originalRtDynamicCast(object, delta, source, target, reference);
        }
        ++castCalls;
        const CastKey key{ vtable, source, target, delta };
        std::optional<std::ptrdiff_t> cached;
        AcquireSRWLockShared(&castLock);
        if (const auto it = castCache.find(key); it != castCache.end()) {
            cached = it->second;
        }
        ReleaseSRWLockShared(&castLock);
        if (cached && castMode == 1) {
            ++castHits;
            return *cached == castFailed ? nullptr : static_cast<char*>(object) + *cached;
        }
        PVOID result = originalRtDynamicCast(object, delta, source, target, reference);
        const auto value = result ? static_cast<char*>(result) - static_cast<char*>(object) : castFailed;
        if (cached) {
            ++castHits;
            if (*cached != value) {
                ++castMismatches;
            }
            return result;
        }
        AcquireSRWLockExclusive(&castLock);
        castCache.emplace(key, value);
        ReleaseSRWLockExclusive(&castLock);
        return result;
    }

    void LogCastSummary(const char* when)
    {
        if (!castMode) {
            return;
        }
        std::size_t entries = 0;
        AcquireSRWLockShared(&castLock);
        entries = castCache.size();
        ReleaseSRWLockShared(&castLock);
        Mark("dynamic casts", std::format("{}\tmode {} calls {} hits {} mismatches {} entries {}", when, castMode, castCalls.load(), castHits.load(),
                                  castMismatches.load(), entries));
        Flush();
    }

    void InstallCastHook()
    {
        if (!castMode) {
            return;
        }
        MODULEINFO info{};
        if (!GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info))) {
            castMode = 0;
            return;
        }
        gameBegin = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
        gameEnd = gameBegin + info.SizeOfImage;
        Hook(Export(L"vcruntime140.dll", "__RTDynamicCast"), &HookedRtDynamicCast, &originalRtDynamicCast, "__RTDynamicCast");
    }

    // ---- menus ---------------------------------------------------------------------------------------

    void MenuFrame(int frame)
    {
        if (frame == 1) {
            Mark("menu frame 1");
            SKSE::GetTaskInterface()->AddUITask([] { MenuFrame(2); });
            return;
        }
        Mark("menu ready");
        menuReady = true;
        LogShaderSummary("menu");
        LogLargeRefSummary("menu");
        iniWindowOpen = false;
        LogIniSummary("menu");
        attrWindowOpen = false;
        LogAttrSummary("menu");
        LogFileIndexSummary("menu");
        LogSeekSummary("menu");
        LogCastSummary("menu");
        Mark("sleep summary", std::format("skipped {} total {} ms", sleepsSkipped.load(), sleepMsSkipped.load()));
        Flush();
    }

    class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
        {
            if (!event) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const std::string_view menu(event->menuName.c_str());
            if (menu == "Main Menu" || menu == "Loading Menu" || menu == "Fader Menu") {
                Mark(std::format("{} {}", menu, event->opening ? "open" : "close"));
            }
            if (menu == "Main Menu" && event->opening && !menuReady.load()) {
                StartDeferred("main menu open");
                SKSE::GetTaskInterface()->AddUITask([] { MenuFrame(1); });
            }
            Flush();
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void OnMessage(Msg* message)
    {
        using M = SKSE::MessagingInterface;
        if (const auto* name = MessageName(message->type)) {
            Mark(std::format("skse {}", name));
        }
        if (IsJoinMessage(message->type)) {
            JoinDeferred("NspStartup");
            LogFormStateHash(MessageName(message->type));
        }
        switch (message->type) {
        case M::kPostLoad:
            pluginLoading = false;
            StopLoadSampler();
            break;
        case M::kInputLoaded:
            if (const auto ui = RE::UI::GetSingleton()) {
                static MenuSink sink;
                ui->AddEventSink<RE::MenuOpenCloseEvent>(&sink);
            }
            break;
        case M::kDataLoaded:
            largeRefLate = true;
            LogLargeRefSummary("data loaded");
            LogFileIndexSummary("data loaded");
            break;
        case M::kPostLoadGame:
            if (settings.bsaBuffered != 0) {
                Mark("bsa opens", std::format("{} unbuffered {} made buffered {}", bsaOpens.load(), bsaUnbuffered.load(), bsaStripped.load()));
            }
            LogShaderSummary("game");
            LogLargeRefSummary("game");
            LogFileIndexSummary("game");
            LogSeekSummary("game");
            LogCastSummary("game");
            break;
        default:
            break;
        }
        Flush();
    }
}

SKSE_PLUGIN_VERSION = [] {
    SKSE::PluginVersionData version{};
    version.PluginVersion(REL::Version{ 0, 1, 0, 0 });
    version.PluginName("NspStartup");
    version.UsesAddressLibrary();
    version.UsesUpdatedStructs();
    return version;
}();

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* skse)
{
    QueryPerformanceFrequency(&qpcFrequency);
    QueryPerformanceCounter(&qpcBase);
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    baseEpochMs = FileTimeEpochMs(now);
    FILETIME created{}, exited{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    createEpochMs = FileTimeEpochMs(created);

    SKSE::Init(skse, SKSE::InitInfo{ .log = false });
    if (const auto directory = SKSE::log::log_directory()) {
        logFile = _wfopen((*directory / L"NspStartup.log").c_str(), L"w");
    }
    settings = ReadSettings();
    kidMode = settings.kidMode;
    largeRefMode = settings.largeRefMode;
    iniMode = settings.iniMode;
    cwdCache = settings.cwdCache;
    attrMode = settings.attrMode;
    fileIndexMode = settings.fileIndex;
    seekMode = settings.seek;
    castMode = settings.cast;
    Mark("process created", std::format("{:.1f}", createEpochMs));
    Mark("NspStartup load", std::format("sleep {} shaders {} defer {} timing {} files {} engine {} kid {}", settings.skipLoadSleep,
                                   settings.shaderCache, settings.deferDataLoaded, settings.messageTiming, settings.fileMarks,
                                   settings.engineMarks, settings.kidMode));
    const auto hooks = MH_Initialize();
    if (hooks != MH_OK && hooks != MH_ERROR_ALREADY_INITIALIZED) {
        Mark("MinHook init failed");
        return false;
    }
    const auto messages = SKSE::GetMessagingInterface();
    if (!messages || !messages->RegisterListener(OnMessage)) {
        Mark("no messaging");
        return false;
    }
    if (settings.messageTiming || settings.deferDataLoaded) {
        InstallMessageTiming();
    }
    codeSkips = ParseCodeSkips(settings.codeSkips);
    InstallCodeSkips();
    Hook(Export(L"kernelbase.dll", "Sleep"), &HookedSleep, &originalSleep, "Sleep");
    Hook(Export(L"kernelbase.dll", "SleepEx"), &HookedSleepEx, &originalSleepEx, "SleepEx");
    InstallShaderHooks();
    InstallEngineMarks();
    InstallLargeRefHook();
    InstallFileIndexHooks();
    InstallIniHooks();
    InstallAttrHooks();
    InstallSeekHooks();
    InstallCastHook();
    ApplyHooks();
    if (settings.loadSampler) {
        samplerThread = std::thread(SamplerLoop, GetCurrentThreadId());
    }
    Flush();
    return true;
}
