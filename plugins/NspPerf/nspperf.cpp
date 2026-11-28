// SPDX-License-Identifier: MIT
// NspPerf: answers directory listings and attribute probes under the virtual Data folder from a merged
// tree that is built natively at plugin load. Through MO2's USVFS each listing of a Data subfolder
// costs milliseconds, because USVFS merges every mod's copy of that folder per call; the game walks
// the whole loose tree that way at startup. With ServeOpens, read-only opens of existing files are
// sent straight to the winning mod's real file, and opens of names the tree knows are absent fail
// without reaching USVFS; reads then go to that handle as before.
//
// Correctness rules:
// - Only callers outside any of these hooks are answered; nested calls (USVFS internals, our own
//   pass-through) always reach the original function.
// - A folder that anything writes into (create, delete, rename, mkdir) is dropped from the tree for
//   the rest of the session, so later listings and probes there go back to USVFS.
// - Until the tree is ready every call passes through.
#include <windows.h>
#include <winternl.h>
#include <psapi.h>
#include <intrin.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct SKSEPluginVersionData
{
    std::uint32_t dataVersion;
    std::uint32_t pluginVersion;
    char name[256];
    char author[256];
    char supportEmail[252];
    std::uint32_t versionIndependenceEx;
    std::uint32_t versionIndependence;
    std::uint32_t compatibleVersions[16];
    std::uint32_t seVersionRequired;
};

extern "C" __declspec(dllexport) constinit SKSEPluginVersionData SKSEPlugin_Version = {
    1, 1, "NspPerf", "", "",
    1,            // no game struct use
    (1 << 0) | (1 << 2),
    {}, 0};

namespace
{
    // ---- log ----------------------------------------------------------------------------------
    std::mutex logLock;
    std::wstring logPath;
    LARGE_INTEGER qpcFreq, qpcStart;

    double Now()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return double(t.QuadPart - qpcStart.QuadPart) / double(qpcFreq.QuadPart);
    }

    void Log(const char* fmt, ...)
    {
        char buf[2048];
        va_list args;
        va_start(args, fmt);
        int n = std::snprintf(buf, sizeof buf, "[%8.3f] ", Now());
        std::vsnprintf(buf + n, sizeof buf - n, fmt, args);
        va_end(args);
        std::lock_guard g(logLock);
        if (FILE* f = _wfopen(logPath.c_str(), L"ab")) {
            std::fputs(buf, f);
            std::fputs("\r\n", f);
            std::fclose(f);
        }
    }

    std::string Narrow(std::wstring_view w)
    {
        std::string s(w.size() * 3 + 1, '\0');
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
        s.resize(std::max(n, 0));
        return s;
    }

    // ---- paths --------------------------------------------------------------------------------
    void LowerInPlace(std::wstring& s)
    {
        bool ascii = true;
        for (auto& c : s) {
            if (c >= L'A' && c <= L'Z')
                c = wchar_t(c + 32);
            else if (c == L'/')
                c = L'\\';
            else if (c >= 0x80)
                ascii = false;
        }
        if (!ascii && !s.empty())
            LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), int(s.size()), s.data(), int(s.size()), nullptr, nullptr, 0);
    }

    std::wstring dataLower;  // "c:\...\game root\data"
    std::wstring cwdLower;
    SRWLOCK cwdLock = SRWLOCK_INIT;

    void RefreshCwd(DWORD (WINAPI* get)(DWORD, LPWSTR))
    {
        wchar_t buf[MAX_PATH * 2];
        DWORD n = get(DWORD(std::size(buf)), buf);
        if (n == 0 || n >= std::size(buf))
            return;
        std::wstring s(buf, n);
        LowerInPlace(s);
        AcquireSRWLockExclusive(&cwdLock);
        cwdLower = std::move(s);
        ReleaseSRWLockExclusive(&cwdLock);
    }

    // Returns false when `path` is not under the Data root; `rel` is lowercase, '\' separated, with no
    // leading or trailing separator ("" is the Data root itself).
    bool ToRel(std::wstring_view path, std::wstring& rel)
    {
        if (path.size() >= 4 && (path.substr(0, 4) == L"\\??\\" || path.substr(0, 4) == L"\\\\?\\" || path.substr(0, 4) == L"//?/"))
            path.remove_prefix(4);
        std::wstring full;
        bool absolute = path.size() >= 2 && path[1] == L':';
        if (absolute) {
            full.assign(path);
        } else {
            if (path.empty() || path[0] == L'\\' || path[0] == L'/')
                return false;
            AcquireSRWLockShared(&cwdLock);
            full = cwdLower;
            ReleaseSRWLockShared(&cwdLock);
            if (full.empty())
                return false;
            full += L'\\';
            full.append(path);
        }
        LowerInPlace(full);
        // Canonicalize: collapse separators, drop ".", resolve "..".
        std::wstring out;
        out.reserve(full.size());
        size_t i = 0;
        while (i < full.size()) {
            size_t j = full.find(L'\\', i);
            if (j == std::wstring::npos)
                j = full.size();
            std::wstring_view part(full.data() + i, j - i);
            if (part.empty() || part == L".") {
            } else if (part == L"..") {
                size_t k = out.rfind(L'\\');
                if (k == std::wstring::npos || k < 2)
                    return false;
                out.resize(k);
            } else {
                if (!out.empty())
                    out += L'\\';
                out.append(part);
            }
            i = j + 1;
        }
        // Win32 strips trailing dots and spaces from the last component; such names never match here.
        if (out.size() < dataLower.size() || out.compare(0, dataLower.size(), dataLower) != 0)
            return false;
        if (out.size() == dataLower.size()) {
            rel.clear();
            return true;
        }
        if (out[dataLower.size()] != L'\\')
            return false;
        rel.assign(out, dataLower.size() + 1);
        return true;
    }

    // ---- tree ---------------------------------------------------------------------------------
    struct Entry
    {
        std::uint32_t nameOff;
        std::uint32_t nameLen;
        DWORD attrs;
        std::uint32_t seq;
        ULONGLONG size;
        FILETIME created, accessed, written;
    };

    struct Dir
    {
        std::vector<Entry> children;  // sorted case-insensitively, one per name
    };

    std::vector<wchar_t> names;
    std::unordered_map<std::wstring, Dir> dirs;
    std::atomic<bool> ready{false};
    bool serveRootListing = false;
    bool serveOpens = false;
    std::vector<std::wstring> sourceRoots;  // indexed by Entry::seq
    std::atomic<std::uint64_t> openServed{0}, openMissing{0}, openPass{0}, verifyOpens{0}, verifyOpenBad{0};

    std::atomic<int> verifyLeft{0};
    std::atomic<std::uint64_t> verifyCaseBad{0};
    std::atomic<std::uint64_t> verifyListings{0}, verifyListingBad{0}, verifyStats{0}, verifyStatBad{0};

    std::unordered_set<std::wstring> dirty;
    std::atomic<bool> anyDirty{false};
    SRWLOCK dirtyLock = SRWLOCK_INIT;

    int CompareName(const wchar_t* a, int la, const wchar_t* b, int lb)
    {
        return CompareStringOrdinal(a, la, b, lb, TRUE) - CSTR_EQUAL;
    }

    bool IsDirty(const std::wstring& relDir)
    {
        if (!anyDirty.load(std::memory_order_acquire))
            return false;
        AcquireSRWLockShared(&dirtyLock);
        bool d = dirty.contains(relDir);
        ReleaseSRWLockShared(&dirtyLock);
        return d;
    }

    std::atomic<std::uint64_t> statHit{0}, statMiss{0}, statPass{0}, listServed{0}, listPass{0}, listEntries{0}, dirtied{0};

    void MarkDirty(std::wstring_view path, const char* why)
    {
        if (!ready.load(std::memory_order_acquire))
            return;
        std::wstring rel;
        if (!ToRel(path, rel))
            return;
        std::wstring parent = rel.substr(0, rel.rfind(L'\\') == std::wstring::npos ? 0 : rel.rfind(L'\\'));
        AcquireSRWLockExclusive(&dirtyLock);
        bool added = dirty.insert(parent).second;
        dirty.insert(rel);
        ReleaseSRWLockExclusive(&dirtyLock);
        anyDirty.store(true, std::memory_order_release);
        if (added && dirtied.fetch_add(1) < 50)
            Log("dirty %s: %s", why, Narrow(rel).c_str());
    }

    const Dir* FindDir(const std::wstring& rel)
    {
        auto it = dirs.find(rel);
        return it == dirs.end() ? nullptr : &it->second;
    }

    enum class Probe { pass, found, missing };

    Probe Lookup(std::wstring_view path, Entry& out, std::wstring* relOut = nullptr)
    {
        if (!ready.load(std::memory_order_acquire))
            return Probe::pass;
        std::wstring local;
        std::wstring& rel = relOut ? *relOut : local;
        if (!ToRel(path, rel) || rel.empty())
            return Probe::pass;
        size_t cut = rel.rfind(L'\\');
        std::wstring parent = cut == std::wstring::npos ? std::wstring() : rel.substr(0, cut);
        std::wstring_view name = cut == std::wstring::npos ? std::wstring_view(rel) : std::wstring_view(rel).substr(cut + 1);
        if (name.find_first_of(L"*?") != std::wstring_view::npos)
            return Probe::pass;
        if (IsDirty(parent))
            return Probe::pass;
        const Dir* dir = FindDir(parent);
        if (!dir)
            return Probe::pass;
        auto it = std::lower_bound(dir->children.begin(), dir->children.end(), name, [](const Entry& e, std::wstring_view n) {
            return CompareName(&names[e.nameOff], int(e.nameLen), n.data(), int(n.size())) < 0;
        });
        if (it != dir->children.end() && CompareName(&names[it->nameOff], int(it->nameLen), name.data(), int(name.size())) == 0) {
            out = *it;
            return Probe::found;
        }
        return Probe::missing;
    }

    // ---- build --------------------------------------------------------------------------------
    struct WalkDir
    {
        std::wstring rel;
        std::vector<Entry> entries;  // nameOff into the source's own arena
    };

    struct Source
    {
        std::wstring root;
        std::vector<WalkDir> dirs;
        std::vector<wchar_t> arena;
        std::uint64_t files = 0;
        double seconds = 0;
    };

    bool Skipped(std::wstring_view name, bool isDir)
    {
        if (name == L"." || name == L"..")
            return true;
        constexpr std::wstring_view hidden = L".mohidden";
        if (name.size() >= hidden.size() && CompareName(name.data() + name.size() - hidden.size(), int(hidden.size()), hidden.data(), int(hidden.size())) == 0)
            return true;
        return isDir && CompareName(name.data(), int(name.size()), L".git", 4) == 0;
    }

    void Walk(Source& s)
    {
        double t0 = Now();
        std::vector<std::pair<std::wstring, std::wstring>> stack{{s.root, L""}};
        WIN32_FIND_DATAW fd;
        while (!stack.empty()) {
            auto [real, rel] = std::move(stack.back());
            stack.pop_back();
            HANDLE h = FindFirstFileExW((real + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            WalkDir wd{rel, {}};
            do {
                std::wstring_view name(fd.cFileName);
                bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (Skipped(name, isDir))
                    continue;
                Entry e{std::uint32_t(s.arena.size()), std::uint32_t(name.size()), fd.dwFileAttributes, 0,
                        (ULONGLONG(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow, fd.ftCreationTime, fd.ftLastAccessTime, fd.ftLastWriteTime};
                s.arena.insert(s.arena.end(), name.begin(), name.end());
                wd.entries.push_back(e);
                if (isDir) {
                    std::wstring lower(name);
                    LowerInPlace(lower);
                    stack.emplace_back(real + L"\\" + std::wstring(name), rel.empty() ? lower : rel + L"\\" + lower);
                } else {
                    ++s.files;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            s.dirs.push_back(std::move(wd));
        }
        s.seconds = Now() - t0;
    }

    std::wstring IniString(const std::wstring& file, const wchar_t* section, const wchar_t* key, const wchar_t* def)
    {
        wchar_t buf[2048];
        GetPrivateProfileStringW(section, key, def, buf, DWORD(std::size(buf)), file.c_str());
        return buf;
    }

    std::wstring Slashes(std::wstring s)
    {
        for (auto& c : s)
            if (c == L'/')
                c = L'\\';
        while (!s.empty() && s.back() == L'\\')
            s.pop_back();
        return s;
    }

    bool InstallHooks();

    void Build(std::wstring ini)
    {
        double t0 = Now();
        PROCESS_MEMORY_COUNTERS_EX mem0{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem0), sizeof mem0);

        std::wstring instance = Slashes(IniString(ini, L"NspPerf", L"Instance", L""));
        std::wstring profile = IniString(ini, L"NspPerf", L"Profile", L"");
        serveRootListing = GetPrivateProfileIntW(L"NspPerf", L"ServeRootListing", 0, ini.c_str()) != 0;
        serveOpens = GetPrivateProfileIntW(L"NspPerf", L"ServeOpens", 0, ini.c_str()) != 0;
        verifyLeft = GetPrivateProfileIntW(L"NspPerf", L"Verify", 0, ini.c_str());
        int threads = GetPrivateProfileIntW(L"NspPerf", L"Threads", 8, ini.c_str());
        std::wstring moIni = instance + L"\\ModOrganizer.ini";
        std::wstring modsDir = Slashes(IniString(moIni, L"Settings", L"mod_directory", (instance + L"\\mods").c_str()));
        std::wstring overwrite = Slashes(IniString(moIni, L"Settings", L"overwrite_directory", (instance + L"\\overwrite").c_str()));
        std::wstring profiles = Slashes(IniString(moIni, L"Settings", L"profiles_directory", (instance + L"\\profiles").c_str()));

        // The real (unmerged) Data folder, reached through the volume name so USVFS does not merge it.
        std::wstring dataReal;
        {
            wchar_t vol[MAX_PATH];
            std::wstring data(dataLower);
            if (GetVolumeNameForVolumeMountPointW((data.substr(0, 2) + L"\\").c_str(), vol, MAX_PATH))
                dataReal = std::wstring(vol) + data.substr(3);
        }

        std::vector<std::wstring> enabled;  // modlist.txt lists the highest priority first
        if (FILE* f = _wfopen((profiles + L"\\" + profile + L"\\modlist.txt").c_str(), L"rb")) {
            char line[4096];
            while (std::fgets(line, sizeof line, f)) {
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r'))
                    l.pop_back();
                if (l.size() > 1 && l[0] == '+') {
                    std::wstring w(l.size() * 2, L'\0');
                    int n = MultiByteToWideChar(CP_UTF8, 0, l.data() + 1, int(l.size() - 1), w.data(), int(w.size()));
                    w.resize(std::max(n, 0));
                    enabled.push_back(w);
                }
            }
            std::fclose(f);
        }
        if (enabled.empty() || dataReal.empty()) {
            Log("not starting: %zu enabled mods, data root '%s'", enabled.size(), Narrow(dataReal).c_str());
            return;
        }

        std::vector<Source> sources;
        sources.reserve(enabled.size() + 2);
        sources.push_back({dataReal});
        for (auto it = enabled.rbegin(); it != enabled.rend(); ++it)
            sources.push_back({modsDir + L"\\" + *it});
        sources.push_back({overwrite});

        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < std::max(1, threads); ++t)
            pool.emplace_back([&] {
                for (size_t i; (i = next.fetch_add(1)) < sources.size();)
                    Walk(sources[i]);
            });
        for (auto& t : pool)
            t.join();
        double walked = Now();

        std::uint64_t files = 0, listings = 0;
        double slowest = 0;
        std::wstring slowestRoot;
        std::uint32_t seq = 0;
        for (auto& s : sources) {
            sourceRoots.push_back(s.root);
            files += s.files;
            listings += s.dirs.size();
            if (s.seconds > slowest) {
                slowest = s.seconds;
                slowestRoot = s.root;
            }
            for (auto& wd : s.dirs) {
                auto& dir = dirs[wd.rel];
                for (auto e : wd.entries) {
                    e.seq = seq;
                    std::uint32_t off = std::uint32_t(names.size());
                    names.insert(names.end(), s.arena.begin() + e.nameOff, s.arena.begin() + e.nameOff + e.nameLen);
                    e.nameOff = off;
                    dir.children.push_back(e);
                }
            }
            ++seq;
            std::vector<WalkDir>().swap(s.dirs);
            std::vector<wchar_t>().swap(s.arena);
        }
        std::uint64_t kept = 0;
        for (auto& [rel, dir] : dirs) {
            auto& c = dir.children;
            // Highest priority (latest source) first within a name, then keep only that one.
            std::sort(c.begin(), c.end(), [](const Entry& a, const Entry& b) {
                int r = CompareName(&names[a.nameOff], int(a.nameLen), &names[b.nameOff], int(b.nameLen));
                return r != 0 ? r < 0 : a.seq > b.seq;
            });
            // USVFS builds its tree from the base folder up through the mods and reuses a node once it
            // exists, so a merged name keeps the casing of the lowest source that has it, while size,
            // times and attributes come from the highest one.
            for (size_t i = 0; i < c.size();) {
                size_t j = i + 1;
                while (j < c.size() && CompareName(&names[c[i].nameOff], int(c[i].nameLen), &names[c[j].nameOff], int(c[j].nameLen)) == 0)
                    ++j;
                c[i].nameOff = c[j - 1].nameOff;
                c[i].nameLen = c[j - 1].nameLen;
                i = j;
            }
            c.erase(std::unique(c.begin(), c.end(), [](const Entry& a, const Entry& b) {
                return CompareName(&names[a.nameOff], int(a.nameLen), &names[b.nameOff], int(b.nameLen)) == 0;
            }), c.end());
            c.shrink_to_fit();
            kept += c.size();
        }
        // A name that is a file in a higher-priority mod and a folder in a lower one keeps the
        // folder's subtree here; USVFS shows the file, so drop such subtrees.
        std::vector<std::wstring> orphans;
        for (auto& [rel, dir] : dirs) {
            if (rel.empty())
                continue;
            size_t cut = rel.rfind(L'\\');
            std::wstring parent = cut == std::wstring::npos ? std::wstring() : rel.substr(0, cut);
            std::wstring_view name = cut == std::wstring::npos ? std::wstring_view(rel) : std::wstring_view(rel).substr(cut + 1);
            auto p = dirs.find(parent);
            bool ok = false;
            if (p != dirs.end()) {
                auto& c = p->second.children;
                auto it = std::lower_bound(c.begin(), c.end(), name, [](const Entry& e, std::wstring_view n) {
                    return CompareName(&names[e.nameOff], int(e.nameLen), n.data(), int(n.size())) < 0;
                });
                ok = it != c.end() && (it->attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                     CompareName(&names[it->nameOff], int(it->nameLen), name.data(), int(name.size())) == 0;
            }
            if (!ok)
                orphans.push_back(rel);
        }
        for (auto& r : orphans)
            dirs.erase(r);
        names.shrink_to_fit();

        PROCESS_MEMORY_COUNTERS_EX mem1{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem1), sizeof mem1);
        Log("built: %zu sources (%zu mods), %llu listings, %llu files, %zu merged folders, %llu entries, %zu orphans; "
            "walk %.2f s (slowest %.2f s %s), merge %.2f s, total %.2f s; private bytes +%.1f MB",
            sources.size(), enabled.size(), listings, files, dirs.size(), kept, orphans.size(), walked - t0, slowest,
            Narrow(slowestRoot).c_str(), Now() - walked, Now() - t0, (double(mem1.PrivateUsage) - double(mem0.PrivateUsage)) / 1048576.0);
        ready.store(true, std::memory_order_release);
    }

    // ---- hooks --------------------------------------------------------------------------------
    thread_local int depth = 0;
    struct Enter
    {
        bool outer;
        Enter() : outer(depth++ == 0) {}
        ~Enter() { --depth; }
    };

    template <class F>
    struct Hook
    {
        F original = nullptr;
    };

    Hook<decltype(&FindFirstFileExW)> findFirstFileExW;
    Hook<decltype(&FindFirstFileExA)> findFirstFileExA;
    Hook<decltype(&FindFirstFileW)> findFirstFileW;
    Hook<decltype(&FindFirstFileA)> findFirstFileA;
    Hook<decltype(&FindNextFileW)> findNextFileW;
    Hook<decltype(&FindNextFileA)> findNextFileA;
    Hook<decltype(&FindClose)> findClose;
    Hook<decltype(&GetFileAttributesW)> getFileAttributesW;
    Hook<decltype(&GetFileAttributesA)> getFileAttributesA;
    Hook<decltype(&GetFileAttributesExW)> getFileAttributesExW;
    Hook<decltype(&GetFileAttributesExA)> getFileAttributesExA;
    Hook<decltype(&SetCurrentDirectoryW)> setCurrentDirectoryW;
    Hook<decltype(&SetCurrentDirectoryA)> setCurrentDirectoryA;
    Hook<decltype(&CreateFileW)> createFileW;
    Hook<decltype(&CreateFileA)> createFileA;
    Hook<decltype(&CreateFile2)> createFile2;
    Hook<decltype(&CreateDirectoryW)> createDirectoryW;
    Hook<decltype(&CreateDirectoryA)> createDirectoryA;
    Hook<decltype(&DeleteFileW)> deleteFileW;
    Hook<decltype(&DeleteFileA)> deleteFileA;
    Hook<decltype(&RemoveDirectoryW)> removeDirectoryW;
    Hook<decltype(&RemoveDirectoryA)> removeDirectoryA;
    Hook<decltype(&MoveFileExW)> moveFileExW;
    Hook<decltype(&MoveFileWithProgressW)> moveFileWithProgressW;
    using NtQueryAttributesFile_t = NTSTATUS(NTAPI*)(POBJECT_ATTRIBUTES, PVOID);
    Hook<NtQueryAttributesFile_t> ntQueryAttributesFile;
    Hook<NtQueryAttributesFile_t> ntQueryFullAttributesFile;

    std::wstring Widen(LPCSTR s)
    {
        if (!s)
            return {};
        UINT cp = AreFileApisANSI() ? CP_ACP : CP_OEMCP;
        int n = MultiByteToWideChar(cp, 0, s, -1, nullptr, 0);
        std::wstring w(std::max(n, 1), L'\0');
        MultiByteToWideChar(cp, 0, s, -1, w.data(), n);
        w.resize(std::max(n - 1, 0));
        return w;
    }

    // Listings served from the tree; handles are heap objects tracked in a set.
    void VerifyListing(LPCWSTR pattern, const Dir* dir);
    void VerifyStat(std::wstring_view path, Probe p, const Entry& e);

    struct Listing
    {
        const Dir* dir;
        size_t pos;  // 0 and 1 are "." and ".."
    };
    std::unordered_set<HANDLE> listings;
    SRWLOCK listingsLock = SRWLOCK_INIT;

    Listing* AsListing(HANDLE h)
    {
        AcquireSRWLockShared(&listingsLock);
        bool ours = listings.contains(h);
        ReleaseSRWLockShared(&listingsLock);
        return ours ? static_cast<Listing*>(h) : nullptr;
    }

    void FillW(const Listing& l, size_t pos, WIN32_FIND_DATAW* fd, bool basic)
    {
        ZeroMemory(fd, sizeof *fd);
        if (pos < 2) {
            fd->dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
            wcscpy_s(fd->cFileName, pos == 0 ? L"." : L"..");
            return;
        }
        const Entry& e = l.dir->children[pos - 2];
        fd->dwFileAttributes = e.attrs;
        fd->ftCreationTime = e.created;
        fd->ftLastAccessTime = e.accessed;
        fd->ftLastWriteTime = e.written;
        fd->nFileSizeHigh = DWORD(e.size >> 32);
        fd->nFileSizeLow = DWORD(e.size);
        size_t n = std::min<size_t>(e.nameLen, MAX_PATH - 1);
        wmemcpy(fd->cFileName, &names[e.nameOff], n);
        fd->cFileName[n] = 0;
        (void)basic;
    }

    void ToA(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA* a)
    {
        ZeroMemory(a, sizeof *a);
        a->dwFileAttributes = w.dwFileAttributes;
        a->ftCreationTime = w.ftCreationTime;
        a->ftLastAccessTime = w.ftLastAccessTime;
        a->ftLastWriteTime = w.ftLastWriteTime;
        a->nFileSizeHigh = w.nFileSizeHigh;
        a->nFileSizeLow = w.nFileSizeLow;
        UINT cp = AreFileApisANSI() ? CP_ACP : CP_OEMCP;
        WideCharToMultiByte(cp, 0, w.cFileName, -1, a->cFileName, MAX_PATH, nullptr, nullptr);
    }

    // Opens a served listing for `pattern` ("dir\*" or "dir\*.*"), or returns nullptr to pass through.
    Listing* OpenListing(std::wstring_view pattern, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
    {
        if (!ready.load(std::memory_order_acquire) || filter || (flags & FIND_FIRST_EX_CASE_SENSITIVE) ||
            (op != FindExSearchNameMatch && op != FindExSearchLimitToDirectories))
            return nullptr;
        size_t cut = pattern.find_last_of(L"\\/");
        if (cut == std::wstring_view::npos)
            return nullptr;
        std::wstring_view mask = pattern.substr(cut + 1);
        if (mask != L"*" && mask != L"*.*")
            return nullptr;
        std::wstring rel;
        if (!ToRel(pattern.substr(0, cut), rel))
            return nullptr;
        if (rel.empty() && !serveRootListing)
            return nullptr;
        if (IsDirty(rel))
            return nullptr;
        const Dir* dir = FindDir(rel);
        if (!dir)
            return nullptr;
        auto* l = new Listing{dir, 0};
        AcquireSRWLockExclusive(&listingsLock);
        listings.insert(l);
        ReleaseSRWLockExclusive(&listingsLock);
        listServed.fetch_add(1, std::memory_order_relaxed);
        listEntries.fetch_add(dir->children.size(), std::memory_order_relaxed);
        return l;
    }

    HANDLE WINAPI HookFindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
    {
        Enter guard;
        if (guard.outer && path && data && (level == FindExInfoStandard || level == FindExInfoBasic)) {
            if (Listing* l = OpenListing(path, op, filter, flags)) {
                VerifyListing(path, l->dir);
                FillW(*l, l->pos++, static_cast<WIN32_FIND_DATAW*>(data), level == FindExInfoBasic);
                SetLastError(ERROR_SUCCESS);
                return l;
            }
            listPass.fetch_add(1, std::memory_order_relaxed);
        }
        return findFirstFileExW.original(path, level, data, op, filter, flags);
    }

    HANDLE WINAPI HookFindFirstFileW(LPCWSTR path, LPWIN32_FIND_DATAW data)
    {
        Enter guard;
        if (guard.outer && path && data) {
            if (Listing* l = OpenListing(path, FindExSearchNameMatch, nullptr, 0)) {
                FillW(*l, l->pos++, data, false);
                SetLastError(ERROR_SUCCESS);
                return l;
            }
            listPass.fetch_add(1, std::memory_order_relaxed);
        }
        return findFirstFileW.original(path, data);
    }

    HANDLE WINAPI HookFindFirstFileExA(LPCSTR path, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
    {
        Enter guard;
        if (guard.outer && path && data && (level == FindExInfoStandard || level == FindExInfoBasic)) {
            if (Listing* l = OpenListing(Widen(path), op, filter, flags)) {
                WIN32_FIND_DATAW w;
                FillW(*l, l->pos++, &w, level == FindExInfoBasic);
                ToA(w, static_cast<WIN32_FIND_DATAA*>(data));
                SetLastError(ERROR_SUCCESS);
                return l;
            }
            listPass.fetch_add(1, std::memory_order_relaxed);
        }
        return findFirstFileExA.original(path, level, data, op, filter, flags);
    }

    HANDLE WINAPI HookFindFirstFileA(LPCSTR path, LPWIN32_FIND_DATAA data)
    {
        Enter guard;
        if (guard.outer && path && data) {
            if (Listing* l = OpenListing(Widen(path), FindExSearchNameMatch, nullptr, 0)) {
                WIN32_FIND_DATAW w;
                FillW(*l, l->pos++, &w, false);
                ToA(w, data);
                SetLastError(ERROR_SUCCESS);
                return l;
            }
            listPass.fetch_add(1, std::memory_order_relaxed);
        }
        return findFirstFileA.original(path, data);
    }

    BOOL WINAPI HookFindNextFileW(HANDLE h, LPWIN32_FIND_DATAW data)
    {
        Enter guard;
        if (Listing* l = AsListing(h)) {
            if (l->pos >= l->dir->children.size() + 2) {
                SetLastError(ERROR_NO_MORE_FILES);
                return FALSE;
            }
            FillW(*l, l->pos++, data, false);
            return TRUE;
        }
        return findNextFileW.original(h, data);
    }

    BOOL WINAPI HookFindNextFileA(HANDLE h, LPWIN32_FIND_DATAA data)
    {
        Enter guard;
        if (Listing* l = AsListing(h)) {
            if (l->pos >= l->dir->children.size() + 2) {
                SetLastError(ERROR_NO_MORE_FILES);
                return FALSE;
            }
            WIN32_FIND_DATAW w;
            FillW(*l, l->pos++, &w, false);
            ToA(w, data);
            return TRUE;
        }
        return findNextFileA.original(h, data);
    }

    BOOL WINAPI HookFindClose(HANDLE h)
    {
        Enter guard;
        if (Listing* l = AsListing(h)) {
            AcquireSRWLockExclusive(&listingsLock);
            listings.erase(h);
            ReleaseSRWLockExclusive(&listingsLock);
            delete l;
            return TRUE;
        }
        return findClose.original(h);
    }

    Probe Stat(std::wstring_view path, Entry& e)
    {
        Probe p = Lookup(path, e);
        VerifyStat(path, p, e);
        (p == Probe::found ? statHit : p == Probe::missing ? statMiss : statPass).fetch_add(1, std::memory_order_relaxed);
        return p;
    }

    // Verify mode: compares served answers with what the original (USVFS) call returns, for the first N of each.
    void VerifyListing(LPCWSTR pattern, const Dir* dir)
    {
        if (verifyLeft.fetch_sub(1) <= 0)
            return;
        WIN32_FIND_DATAW fd;
        HANDLE h = findFirstFileExW.original(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        std::vector<std::wstring> real;
        if (h != INVALID_HANDLE_VALUE) {
            do {
                std::wstring n(fd.cFileName);
                if (n != L"." && n != L"..")
                    real.push_back(n);
            } while (findNextFileW.original(h, &fd));
            findClose.original(h);
        }
        std::vector<std::wstring> ours;
        for (auto& e : dir->children) {
            ours.emplace_back(&names[e.nameOff], e.nameLen);
        }
        std::sort(real.begin(), real.end());
        std::sort(ours.begin(), ours.end());
        if (real != ours) {
            std::vector<std::wstring> caseOnlyReal, caseOnlyOurs;
            std::set_difference(real.begin(), real.end(), ours.begin(), ours.end(), std::back_inserter(caseOnlyReal));
            std::set_difference(ours.begin(), ours.end(), real.begin(), real.end(), std::back_inserter(caseOnlyOurs));
            if (verifyCaseBad.fetch_add(1) < 20)
                Log("verify listing CASE %s: usvfs '%s' ours '%s' (%zu names differ)", Narrow(pattern).c_str(),
                    caseOnlyReal.empty() ? "" : Narrow(caseOnlyReal[0]).c_str(), caseOnlyOurs.empty() ? "" : Narrow(caseOnlyOurs[0]).c_str(),
                    caseOnlyReal.size());
        }
        for (auto& n : real)
            LowerInPlace(n);
        for (auto& n : ours)
            LowerInPlace(n);
        std::sort(real.begin(), real.end());
        std::sort(ours.begin(), ours.end());
        verifyListings.fetch_add(1);
        if (real != ours) {
            verifyListingBad.fetch_add(1);
            std::vector<std::wstring> onlyReal, onlyOurs;
            std::set_difference(real.begin(), real.end(), ours.begin(), ours.end(), std::back_inserter(onlyReal));
            std::set_difference(ours.begin(), ours.end(), real.begin(), real.end(), std::back_inserter(onlyOurs));
            Log("verify listing MISMATCH %s: usvfs %zu ours %zu; only usvfs %zu (first %s), only ours %zu (first %s)",
                Narrow(pattern).c_str(), real.size(), ours.size(), onlyReal.size(), onlyReal.empty() ? "" : Narrow(onlyReal[0]).c_str(),
                onlyOurs.size(), onlyOurs.empty() ? "" : Narrow(onlyOurs[0]).c_str());
        }
    }

    void VerifyStat(std::wstring_view path, Probe p, const Entry& e)
    {
        if (p == Probe::pass || verifyLeft.fetch_sub(1) <= 0)
            return;
        std::wstring w(path);
        if (w.size() >= 4 && w.compare(0, 4, L"\\??\\") == 0)
            w[1] = L'\\';
        WIN32_FILE_ATTRIBUTE_DATA d{};
        BOOL ok = getFileAttributesExW.original(w.c_str(), GetFileExInfoStandard, &d);
        verifyStats.fetch_add(1);
        bool same = ok ? (p == Probe::found && ((d.dwFileAttributes ^ e.attrs) & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                          (((ULONGLONG(d.nFileSizeHigh) << 32) | d.nFileSizeLow) == e.size || (e.attrs & FILE_ATTRIBUTE_DIRECTORY)))
                       : p == Probe::missing;
        if (!same) {
            verifyStatBad.fetch_add(1);
            Log("verify stat MISMATCH %s: usvfs %s, ours %s", Narrow(w).c_str(), ok ? "found" : "missing", p == Probe::found ? "found" : "missing");
        }
    }

    DWORD WINAPI HookGetFileAttributesW(LPCWSTR path)
    {
        Enter guard;
        Entry e;
        if (guard.outer && path) {
            switch (Stat(path, e)) {
            case Probe::found: SetLastError(ERROR_SUCCESS); return e.attrs;
            case Probe::missing: SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES;
            default: break;
            }
        }
        return getFileAttributesW.original(path);
    }

    DWORD WINAPI HookGetFileAttributesA(LPCSTR path)
    {
        Enter guard;
        Entry e;
        if (guard.outer && path) {
            switch (Stat(Widen(path), e)) {
            case Probe::found: SetLastError(ERROR_SUCCESS); return e.attrs;
            case Probe::missing: SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES;
            default: break;
            }
        }
        return getFileAttributesA.original(path);
    }

    void FillAttr(const Entry& e, WIN32_FILE_ATTRIBUTE_DATA* d)
    {
        d->dwFileAttributes = e.attrs;
        d->ftCreationTime = e.created;
        d->ftLastAccessTime = e.accessed;
        d->ftLastWriteTime = e.written;
        d->nFileSizeHigh = DWORD(e.size >> 32);
        d->nFileSizeLow = DWORD(e.size);
    }

    BOOL WINAPI HookGetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID info)
    {
        Enter guard;
        Entry e;
        if (guard.outer && path && info && level == GetFileExInfoStandard) {
            switch (Stat(path, e)) {
            case Probe::found: FillAttr(e, static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(info)); SetLastError(ERROR_SUCCESS); return TRUE;
            case Probe::missing: SetLastError(ERROR_FILE_NOT_FOUND); return FALSE;
            default: break;
            }
        }
        return getFileAttributesExW.original(path, level, info);
    }

    BOOL WINAPI HookGetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID info)
    {
        Enter guard;
        Entry e;
        if (guard.outer && path && info && level == GetFileExInfoStandard) {
            switch (Stat(Widen(path), e)) {
            case Probe::found: FillAttr(e, static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(info)); SetLastError(ERROR_SUCCESS); return TRUE;
            case Probe::missing: SetLastError(ERROR_FILE_NOT_FOUND); return FALSE;
            default: break;
            }
        }
        return getFileAttributesExA.original(path, level, info);
    }

    constexpr NTSTATUS statusNameNotFound = NTSTATUS(0xC0000034L);

    struct FileBasicInformation
    {
        LARGE_INTEGER created, accessed, written, changed;
        ULONG attrs;
    };
    struct FileNetworkOpenInformation
    {
        LARGE_INTEGER created, accessed, written, changed, allocation, endOfFile;
        ULONG attrs;
    };

    LARGE_INTEGER Li(FILETIME t)
    {
        LARGE_INTEGER l;
        l.LowPart = t.dwLowDateTime;
        l.HighPart = LONG(t.dwHighDateTime);
        return l;
    }

    bool NtPath(POBJECT_ATTRIBUTES a, std::wstring_view& out)
    {
        if (!a || a->RootDirectory || !a->ObjectName || !a->ObjectName->Buffer)
            return false;
        out = std::wstring_view(a->ObjectName->Buffer, a->ObjectName->Length / sizeof(wchar_t));
        return out.size() >= 4 && out.substr(0, 4) == L"\\??\\";
    }

    NTSTATUS NTAPI HookNtQueryAttributesFile(POBJECT_ATTRIBUTES a, PVOID info)
    {
        Enter guard;
        std::wstring_view path;
        Entry e;
        if (guard.outer && info && NtPath(a, path)) {
            switch (Stat(path, e)) {
            case Probe::found: {
                auto* b = static_cast<FileBasicInformation*>(info);
                b->created = Li(e.created);
                b->accessed = Li(e.accessed);
                b->written = b->changed = Li(e.written);
                b->attrs = e.attrs;
                return 0;
            }
            case Probe::missing: return statusNameNotFound;
            default: break;
            }
        }
        return ntQueryAttributesFile.original(a, info);
    }

    NTSTATUS NTAPI HookNtQueryFullAttributesFile(POBJECT_ATTRIBUTES a, PVOID info)
    {
        Enter guard;
        std::wstring_view path;
        Entry e;
        if (guard.outer && info && NtPath(a, path)) {
            switch (Stat(path, e)) {
            case Probe::found: {
                auto* b = static_cast<FileNetworkOpenInformation*>(info);
                b->created = Li(e.created);
                b->accessed = Li(e.accessed);
                b->written = b->changed = Li(e.written);
                b->allocation.QuadPart = LONGLONG((e.size + 4095) & ~4095ull);
                b->endOfFile.QuadPart = LONGLONG(e.size);
                b->attrs = e.attrs;
                return 0;
            }
            case Probe::missing: return statusNameNotFound;
            default: break;
            }
        }
        return ntQueryFullAttributesFile.original(a, info);
    }

    BOOL WINAPI HookSetCurrentDirectoryW(LPCWSTR path)
    {
        BOOL r = setCurrentDirectoryW.original(path);
        if (r)
            RefreshCwd(GetCurrentDirectoryW);
        return r;
    }

    BOOL WINAPI HookSetCurrentDirectoryA(LPCSTR path)
    {
        BOOL r = setCurrentDirectoryA.original(path);
        if (r)
            RefreshCwd(GetCurrentDirectoryW);
        return r;
    }

    bool Writes(DWORD access, DWORD disposition)
    {
        constexpr DWORD writeBits = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE | WRITE_DAC;
        return (access & writeBits) || disposition == CREATE_NEW || disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS ||
               disposition == TRUNCATE_EXISTING;
    }

    std::wstring FinalPath(HANDLE h)
    {
        wchar_t buf[1024];
        DWORD n = GetFinalPathNameByHandleW(h, buf, DWORD(std::size(buf)), FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
        return n && n < std::size(buf) ? std::wstring(buf, n) : std::wstring();
    }

    // Verify mode: opens the same name through USVFS as well and checks that both handles reach the same file.
    void VerifyOpen(std::wstring_view path, HANDLE ours, DWORD access, DWORD share, DWORD flags)
    {
        if (verifyLeft.fetch_sub(1) <= 0)
            return;
        std::wstring w(path);
        HANDLE h = createFileW.original(w.c_str(), access, share | FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr);
        verifyOpens.fetch_add(1);
        std::wstring a = ours == INVALID_HANDLE_VALUE ? std::wstring() : FinalPath(ours);
        std::wstring b = h == INVALID_HANDLE_VALUE ? std::wstring() : FinalPath(h);
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
        if (CompareName(a.data(), int(a.size()), b.data(), int(b.size())) != 0) {
            if (verifyOpenBad.fetch_add(1) < 20)
                Log("verify open MISMATCH %s: usvfs '%s' ours '%s'", Narrow(w).c_str(), Narrow(b).c_str(), Narrow(a).c_str());
        }
    }

    // Read-only open of an existing name: the winning source's real file, or "not found" when the tree
    // knows the name is absent. Anything else (writes, folders, unknown or dirty folders) passes through.
    HANDLE ServeOpen(std::wstring_view path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, bool& served)
    {
        served = false;
        if (!serveOpens || disp != OPEN_EXISTING || Writes(access, disp))
            return INVALID_HANDLE_VALUE;
        Entry e;
        std::wstring rel;
        Probe p = Lookup(path, e, &rel);
        if (p == Probe::pass || (p == Probe::found && ((e.attrs & FILE_ATTRIBUTE_DIRECTORY) || e.seq >= sourceRoots.size()))) {
            openPass.fetch_add(1, std::memory_order_relaxed);
            return INVALID_HANDLE_VALUE;
        }
        served = true;
        HANDLE h = INVALID_HANDLE_VALUE;
        if (p == Probe::missing) {
            openMissing.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::wstring real = sourceRoots[e.seq] + L"\\" + rel;
            h = createFileW.original(real.c_str(), access, share, sa, OPEN_EXISTING, flags, nullptr);
            openServed.fetch_add(1, std::memory_order_relaxed);
        }
        DWORD err = h == INVALID_HANDLE_VALUE ? (p == Probe::missing ? ERROR_FILE_NOT_FOUND : GetLastError()) : ERROR_SUCCESS;
        VerifyOpen(path, h, access, share, flags);
        SetLastError(err);
        return h;
    }

    HANDLE WINAPI HookCreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
    {
        Enter guard;
        if (guard.outer && path && Writes(access, disp))
            MarkDirty(path, "CreateFileW");
        if (guard.outer && path && !tmpl) {
            bool served;
            HANDLE h = ServeOpen(path, access, share, sa, disp, flags, served);
            if (served)
                return h;
        }
        return createFileW.original(path, access, share, sa, disp, flags, tmpl);
    }

    HANDLE WINAPI HookCreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
    {
        Enter guard;
        if (guard.outer && path && Writes(access, disp))
            MarkDirty(Widen(path), "CreateFileA");
        if (guard.outer && path && !tmpl) {
            bool served;
            HANDLE h = ServeOpen(Widen(path), access, share, sa, disp, flags, served);
            if (served)
                return h;
        }
        return createFileA.original(path, access, share, sa, disp, flags, tmpl);
    }

    HANDLE WINAPI HookCreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS ext)
    {
        Enter guard;
        if (guard.outer && path && Writes(access, disp))
            MarkDirty(path, "CreateFile2");
        if (guard.outer && path && !ext) {
            bool served;
            HANDLE h = ServeOpen(path, access, share, nullptr, disp, FILE_ATTRIBUTE_NORMAL, served);
            if (served)
                return h;
        }
        return createFile2.original(path, access, share, disp, ext);
    }

    BOOL WINAPI HookCreateDirectoryW(LPCWSTR path, LPSECURITY_ATTRIBUTES sa)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(path, "CreateDirectoryW");
        return createDirectoryW.original(path, sa);
    }

    BOOL WINAPI HookCreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES sa)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(Widen(path), "CreateDirectoryA");
        return createDirectoryA.original(path, sa);
    }

    BOOL WINAPI HookDeleteFileW(LPCWSTR path)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(path, "DeleteFileW");
        return deleteFileW.original(path);
    }

    BOOL WINAPI HookDeleteFileA(LPCSTR path)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(Widen(path), "DeleteFileA");
        return deleteFileA.original(path);
    }

    BOOL WINAPI HookRemoveDirectoryW(LPCWSTR path)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(path, "RemoveDirectoryW");
        return removeDirectoryW.original(path);
    }

    BOOL WINAPI HookRemoveDirectoryA(LPCSTR path)
    {
        Enter guard;
        if (guard.outer && path)
            MarkDirty(Widen(path), "RemoveDirectoryA");
        return removeDirectoryA.original(path);
    }

    BOOL WINAPI HookMoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
    {
        Enter guard;
        if (guard.outer) {
            if (from)
                MarkDirty(from, "MoveFileExW");
            if (to)
                MarkDirty(to, "MoveFileExW");
        }
        return moveFileExW.original(from, to, flags);
    }

    BOOL WINAPI HookMoveFileWithProgressW(LPCWSTR from, LPCWSTR to, LPPROGRESS_ROUTINE cb, LPVOID ctx, DWORD flags)
    {
        Enter guard;
        if (guard.outer) {
            if (from)
                MarkDirty(from, "MoveFileWithProgressW");
            if (to)
                MarkDirty(to, "MoveFileWithProgressW");
        }
        return moveFileWithProgressW.original(from, to, cb, ctx, flags);
    }

    // Main-thread waits. While the game loads plugins at startup its main loop polls PeekMessage with
    // nothing else to do (about 38% of the main thread's CPU in a startup profile); while it loads a
    // cell it waits for IOManager tasks in a Sleep loop (about 17 s of a 30 s coc). Both only decide
    // how soon the main thread notices finished work, so neither changes what is loaded.
    DWORD mainThread = 0;
    bool pumpYield = false, sleepFix = false;
    // SleepCap > 0 shortens main-thread sleeps that the game executable itself asks for. Those are poll
    // loops (IOManager task waits ask about 34 ms each while a cell loads), so a shorter sleep only lets the
    // loop look again sooner. Sleeps asked by other DLLs, such as frame limiters, keep their length.
    DWORD sleepCap = 0;
    std::uintptr_t exeLo = 0, exeHi = 0;
    std::atomic<std::uint64_t> sleepsCapped{0};
    std::atomic<std::uint64_t> pumpEmpty{0}, pumpYields{0}, sleeps{0}, sleepAskedUs{0}, sleepTookUs{0};
    thread_local double lastEmptyPoll = 0;
    thread_local int emptyStreak = 0;
    thread_local HANDLE sleepTimer = nullptr;
    thread_local int sleepDepth = 0;

    Hook<decltype(&PeekMessageA)> peekMessageA;
    Hook<decltype(&PeekMessageW)> peekMessageW;
    Hook<decltype(&SleepEx)> sleepExHook;
    Hook<decltype(&Sleep)> sleepHook;

    // A poll that comes back empty within 200 us of the previous empty one is a spin; after 16 in a
    // row the thread waits up to 1 ms, waking at once when input or a message arrives.
    void AfterPoll(BOOL got)
    {
        if (got || GetCurrentThreadId() != mainThread) {
            emptyStreak = 0;
            return;
        }
        pumpEmpty.fetch_add(1, std::memory_order_relaxed);
        double t = Now();
        emptyStreak = (t - lastEmptyPoll < 200e-6) ? emptyStreak + 1 : 0;
        lastEmptyPoll = t;
        if (emptyStreak >= 16) {
            pumpYields.fetch_add(1, std::memory_order_relaxed);
            MsgWaitForMultipleObjectsEx(0, nullptr, 1, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            lastEmptyPoll = Now();
        }
    }

    BOOL WINAPI HookPeekMessageA(LPMSG msg, HWND wnd, UINT lo, UINT hi, UINT remove)
    {
        BOOL got = peekMessageA.original(msg, wnd, lo, hi, remove);
        AfterPoll(got);
        return got;
    }

    BOOL WINAPI HookPeekMessageW(LPMSG msg, HWND wnd, UINT lo, UINT hi, UINT remove)
    {
        BOOL got = peekMessageW.original(msg, wnd, lo, hi, remove);
        AfterPoll(got);
        return got;
    }

    // Sleep(n) ends on a scheduler tick, so a 1 ms poll can take a whole tick. A high-resolution
    // waitable timer sleeps the requested time, never less, which is all Sleep promises.
    bool PreciseSleep(DWORD ms, void* caller)
    {
        if (sleepCap && ms > sleepCap && GetCurrentThreadId() == mainThread && std::uintptr_t(caller) - exeLo < exeHi - exeLo) {
            ms = sleepCap;
            sleepsCapped.fetch_add(1, std::memory_order_relaxed);
        }
        if (!sleepFix || ms == 0 || ms > 50 || GetCurrentThreadId() != mainThread)
            return false;
        if (!sleepTimer)
            sleepTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!sleepTimer)
            return false;
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG(ms) * 10000;
        if (!SetWaitableTimer(sleepTimer, &due, 0, nullptr, nullptr, FALSE))
            return false;
        double t0 = Now();
        WaitForSingleObject(sleepTimer, INFINITE);
        sleeps.fetch_add(1, std::memory_order_relaxed);
        sleepAskedUs.fetch_add(ms * 1000ull, std::memory_order_relaxed);
        sleepTookUs.fetch_add(std::uint64_t((Now() - t0) * 1e6), std::memory_order_relaxed);
        return true;
    }

    DWORD WINAPI HookSleepEx(DWORD ms, BOOL alertable)
    {
        if (sleepDepth == 0 && !alertable) {
            ++sleepDepth;
            bool done = PreciseSleep(ms, _ReturnAddress());
            --sleepDepth;
            if (done)
                return 0;
        }
        ++sleepDepth;
        DWORD r = sleepExHook.original(ms, alertable);
        --sleepDepth;
        return r;
    }

    void WINAPI HookSleep(DWORD ms)
    {
        if (sleepDepth == 0) {
            ++sleepDepth;
            bool done = PreciseSleep(ms, _ReturnAddress());
            --sleepDepth;
            if (done)
                return;
        }
        ++sleepDepth;
        sleepHook.original(ms);
        --sleepDepth;
    }

    // ---- large virtual-memory operations -------------------------------------------------------------
    // AllocWatchMB logs every commit, decommit/release and section view of at least that size with the
    // calling modules, to attribute repeating page-fault bursts. Smaller calls cost one compare.
    SIZE_T allocWatch = 0;
    thread_local bool inAllocLog = false;
    using NtAllocateVirtualMemory_t = NTSTATUS(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
    using NtFreeVirtualMemory_t = NTSTATUS(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
    using NtMapViewOfSection_t = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, DWORD, ULONG, ULONG);
    Hook<NtAllocateVirtualMemory_t> ntAllocateVirtualMemory;
    Hook<NtFreeVirtualMemory_t> ntFreeVirtualMemory;
    Hook<NtMapViewOfSection_t> ntMapViewOfSection;

    void LogBig(const char* op, SIZE_T bytes, void* base, NTSTATUS status)
    {
        if (inAllocLog)
            return;
        inAllocLog = true;
        void* frames[16];
        USHORT n = RtlCaptureStackBackTrace(2, 16, frames, nullptr);
        std::string stack;
        for (USHORT i = 0; i < n; ++i) {
            HMODULE m = nullptr;
            char name[MAX_PATH] = "?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(frames[i]), &m) && m) {
                char full[MAX_PATH];
                DWORD k = GetModuleFileNameA(m, full, MAX_PATH);
                const char* b = full + k;
                while (b > full && b[-1] != '\\' && b[-1] != '/')
                    --b;
                std::snprintf(name, sizeof name, "%s+0x%llx", b,
                              static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(m)));
            } else {
                std::snprintf(name, sizeof name, "0x%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(frames[i])));
            }
            stack += i ? " < " : "";
            stack += name;
        }
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        ULONGLONG epochMs = ((ULONGLONG(ft.dwHighDateTime) << 32 | ft.dwLowDateTime) - 116444736000000000ULL) / 10000;
        Log("bigmem %s MB=%.1f base=%p status=0x%lx tid=%lu main=%d epochMs=%llu stack: %s", op, bytes / 1048576.0, base,
            static_cast<unsigned long>(status), GetCurrentThreadId(), int(GetCurrentThreadId() == mainThread), epochMs, stack.c_str());
        inAllocLog = false;
    }

    NTSTATUS NTAPI HookNtAllocateVirtualMemory(HANDLE process, PVOID* base, ULONG_PTR zeroBits, PSIZE_T size, ULONG type, ULONG protect)
    {
        NTSTATUS s = ntAllocateVirtualMemory.original(process, base, zeroBits, size, type, protect);
        if ((type & MEM_COMMIT) && size && *size >= allocWatch && process == GetCurrentProcess())
            LogBig((type & MEM_RESERVE) ? "reserve+commit" : "commit", *size, base ? *base : nullptr, s);
        return s;
    }

    NTSTATUS NTAPI HookNtFreeVirtualMemory(HANDLE process, PVOID* base, PSIZE_T size, ULONG type)
    {
        SIZE_T bytes = size ? *size : 0;
        void* at = base ? *base : nullptr;
        if (bytes == 0 && at && process == GetCurrentProcess()) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(at, &mbi, sizeof mbi))
                bytes = mbi.RegionSize;
        }
        NTSTATUS s = ntFreeVirtualMemory.original(process, base, size, type);
        if (bytes >= allocWatch && process == GetCurrentProcess())
            LogBig((type & MEM_RELEASE) ? "release" : "decommit", bytes, at, s);
        return s;
    }

    NTSTATUS NTAPI HookNtMapViewOfSection(HANDLE section, HANDLE process, PVOID* base, ULONG_PTR zeroBits, SIZE_T commit, PLARGE_INTEGER offset,
                                          PSIZE_T viewSize, DWORD inherit, ULONG type, ULONG protect)
    {
        NTSTATUS s = ntMapViewOfSection.original(section, process, base, zeroBits, commit, offset, viewSize, inherit, type, protect);
        if (viewSize && *viewSize >= allocWatch && process == GetCurrentProcess())
            LogBig("mapview", *viewSize, base ? *base : nullptr, s);
        return s;
    }

    ULONG TimerResolution100ns()
    {
        using Q = LONG(NTAPI*)(PULONG, PULONG, PULONG);
        static auto q = reinterpret_cast<Q>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryTimerResolution"));
        ULONG lo = 0, hi = 0, cur = 0;
        if (q)
            q(&lo, &hi, &cur);
        return cur;
    }

    template <class F>
    bool Attach(HMODULE kb, HMODULE k32, const char* name, Hook<F>& hook, F detour)
    {
        void* target = kb ? reinterpret_cast<void*>(GetProcAddress(kb, name)) : nullptr;
        if (!target && k32)
            target = reinterpret_cast<void*>(GetProcAddress(k32, name));
        if (!target) {
            Log("hook %s: not exported", name);
            return false;
        }
        MH_STATUS s = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&hook.original));
        if (s != MH_OK) {
            Log("hook %s: %s", name, MH_StatusToString(s));
            return false;
        }
        return true;
    }

    bool InstallHooks()
    {
        if (MH_Initialize() != MH_OK)
            return false;
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll"), k32 = GetModuleHandleW(L"kernel32.dll"), nt = GetModuleHandleW(L"ntdll.dll");
        int ok = 0;
        ok += Attach(kb, k32, "FindFirstFileExW", findFirstFileExW, &HookFindFirstFileExW);
        ok += Attach(kb, k32, "FindFirstFileExA", findFirstFileExA, &HookFindFirstFileExA);
        ok += Attach(kb, k32, "FindFirstFileW", findFirstFileW, &HookFindFirstFileW);
        ok += Attach(kb, k32, "FindFirstFileA", findFirstFileA, &HookFindFirstFileA);
        ok += Attach(kb, k32, "FindNextFileW", findNextFileW, &HookFindNextFileW);
        ok += Attach(kb, k32, "FindNextFileA", findNextFileA, &HookFindNextFileA);
        ok += Attach(kb, k32, "FindClose", findClose, &HookFindClose);
        ok += Attach(kb, k32, "GetFileAttributesW", getFileAttributesW, &HookGetFileAttributesW);
        ok += Attach(kb, k32, "GetFileAttributesA", getFileAttributesA, &HookGetFileAttributesA);
        ok += Attach(kb, k32, "GetFileAttributesExW", getFileAttributesExW, &HookGetFileAttributesExW);
        ok += Attach(kb, k32, "GetFileAttributesExA", getFileAttributesExA, &HookGetFileAttributesExA);
        ok += Attach(kb, k32, "SetCurrentDirectoryW", setCurrentDirectoryW, &HookSetCurrentDirectoryW);
        ok += Attach(kb, k32, "SetCurrentDirectoryA", setCurrentDirectoryA, &HookSetCurrentDirectoryA);
        ok += Attach(kb, k32, "CreateFileW", createFileW, &HookCreateFileW);
        ok += Attach(kb, k32, "CreateFileA", createFileA, &HookCreateFileA);
        ok += Attach(kb, k32, "CreateFile2", createFile2, &HookCreateFile2);
        ok += Attach(kb, k32, "CreateDirectoryW", createDirectoryW, &HookCreateDirectoryW);
        ok += Attach(kb, k32, "CreateDirectoryA", createDirectoryA, &HookCreateDirectoryA);
        ok += Attach(kb, k32, "DeleteFileW", deleteFileW, &HookDeleteFileW);
        ok += Attach(kb, k32, "DeleteFileA", deleteFileA, &HookDeleteFileA);
        ok += Attach(kb, k32, "RemoveDirectoryW", removeDirectoryW, &HookRemoveDirectoryW);
        ok += Attach(kb, k32, "RemoveDirectoryA", removeDirectoryA, &HookRemoveDirectoryA);
        ok += Attach(kb, k32, "MoveFileExW", moveFileExW, &HookMoveFileExW);
        ok += Attach(kb, k32, "MoveFileWithProgressW", moveFileWithProgressW, &HookMoveFileWithProgressW);
        ok += Attach<NtQueryAttributesFile_t>(nt, nullptr, "NtQueryAttributesFile", ntQueryAttributesFile, &HookNtQueryAttributesFile);
        ok += Attach<NtQueryAttributesFile_t>(nt, nullptr, "NtQueryFullAttributesFile", ntQueryFullAttributesFile, &HookNtQueryFullAttributesFile);
        HMODULE user32 = LoadLibraryW(L"user32.dll");
        if (pumpYield) {
            ok += Attach(user32, nullptr, "PeekMessageA", peekMessageA, &HookPeekMessageA);
            ok += Attach(user32, nullptr, "PeekMessageW", peekMessageW, &HookPeekMessageW);
        }
        if (allocWatch) {
            ok += Attach<NtAllocateVirtualMemory_t>(nt, nullptr, "NtAllocateVirtualMemory", ntAllocateVirtualMemory, &HookNtAllocateVirtualMemory);
            ok += Attach<NtFreeVirtualMemory_t>(nt, nullptr, "NtFreeVirtualMemory", ntFreeVirtualMemory, &HookNtFreeVirtualMemory);
            ok += Attach<NtMapViewOfSection_t>(nt, nullptr, "NtMapViewOfSection", ntMapViewOfSection, &HookNtMapViewOfSection);
        }
        if (sleepFix) {
            ok += Attach(kb, k32, "SleepEx", sleepExHook, &HookSleepEx);
            ok += Attach(kb, k32, "Sleep", sleepHook, &HookSleep);
        }
        MH_STATUS s = MH_EnableHook(MH_ALL_HOOKS);
        Log("hooks: %d created, enable %s", ok, MH_StatusToString(s));
        return s == MH_OK;
    }

    void Counters()
    {
        for (int i = 0; i < 120; ++i) {
            Sleep(5000);
            Log("counters: stat hit %llu miss %llu pass %llu; listings served %llu (%llu entries) pass %llu; dirty folders %llu; verified listings %llu (bad %llu, case %llu) stats %llu (bad %llu); opens served %llu missing %llu pass %llu verified %llu (bad %llu)",
                statHit.load(), statMiss.load(), statPass.load(), listServed.load(), listEntries.load(), listPass.load(), dirtied.load(),
                verifyListings.load(), verifyListingBad.load(), verifyCaseBad.load(), verifyStats.load(), verifyStatBad.load(),
                openServed.load(), openMissing.load(), openPass.load(), verifyOpens.load(), verifyOpenBad.load());
            Log("waits: pump empty %llu yields %llu; capped %llu; main sleeps %llu asked %.1f ms took %.1f ms; timer resolution %.3f ms",
                pumpEmpty.load(), pumpYields.load(), sleepsCapped.load(), sleeps.load(), sleepAskedUs.load() / 1000.0, sleepTookUs.load() / 1000.0,
                TimerResolution100ns() / 10000.0);
        }
    }

    void Start(HMODULE self)
    {
        QueryPerformanceFrequency(&qpcFreq);
        QueryPerformanceCounter(&qpcStart);
        wchar_t buf[MAX_PATH * 2];
        DWORD n = GetModuleFileNameW(self, buf, DWORD(std::size(buf)));
        std::wstring dll(buf, n);
        std::wstring ini = dll.substr(0, dll.find_last_of(L"\\/") + 1) + L"NspPerf.ini";
        DWORD m = GetEnvironmentVariableW(L"SKYRIM_DEVTOOLS_RUN_DIR", buf, DWORD(std::size(buf)));
        if (m && m < std::size(buf)) {
            logPath = std::wstring(buf, m) + L"\\nspperf.log";
        } else {
            GetTempPathW(DWORD(std::size(buf)), buf);
            logPath = std::wstring(buf) + L"nspperf.log";
        }
        if (GetPrivateProfileIntW(L"NspPerf", L"Enabled", 1, ini.c_str()) == 0) {
            Log("disabled by ini");
            return;
        }
        n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
        std::wstring exe(buf, n);
        dataLower = exe.substr(0, exe.find_last_of(L"\\/")) + L"\\data";
        LowerInPlace(dataLower);
        RefreshCwd(GetCurrentDirectoryW);
        // SKSE loads plugins on the game's main thread.
        mainThread = GetCurrentThreadId();
        pumpYield = GetPrivateProfileIntW(L"NspPerf", L"PumpYield", 0, ini.c_str()) != 0;
        sleepFix = GetPrivateProfileIntW(L"NspPerf", L"SleepFix", 0, ini.c_str()) != 0;
        sleepCap = GetPrivateProfileIntW(L"NspPerf", L"SleepCap", 0, ini.c_str());
        if (sleepCap)
            sleepFix = true;
        allocWatch = SIZE_T(GetPrivateProfileIntW(L"NspPerf", L"AllocWatchMB", 0, ini.c_str())) << 20;
        {
            MODULEINFO mi{};
            if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &mi, sizeof mi)) {
                exeLo = std::uintptr_t(mi.lpBaseOfDll);
                exeHi = exeLo + mi.SizeOfImage;
            }
        }
        Log("alloc watch %llu MB", static_cast<unsigned long long>(allocWatch >> 20));
        Log("main thread %lu, pump yield %d, sleep fix %d, sleep cap %lu ms, timer resolution %.3f ms", mainThread, int(pumpYield), int(sleepFix), sleepCap,
            TimerResolution100ns() / 10000.0);
        Log("start: data %s, cwd %s, ini %s", Narrow(dataLower).c_str(), Narrow(cwdLower).c_str(), Narrow(ini).c_str());
        if (!InstallHooks())
            return;
        std::thread([ini] {
            Build(ini);
            Counters();
        }).detach();
    }

    HMODULE selfModule;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        selfModule = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

extern "C" __declspec(dllexport) bool SKSEPlugin_Load(const void*)
{
    Start(selfModule);
    return true;
}
