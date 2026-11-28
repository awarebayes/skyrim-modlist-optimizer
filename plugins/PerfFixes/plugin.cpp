// SPDX-License-Identifier: GPL-3.0-or-later
// Links CommonLibSSE-NG (alandtse/CommonLibSSE-NG@7c27a75da3eb0db080c1f1f63f6df1b7cd733c2a, GPL-3.0-or-later).
// The alpha-test predicate follows aers/EngineFixesSkyrim64@af982b0b57d8d8935686faaf1f8c49508baf0bd1 (MIT).
// PerfFixes: render-thread fast paths for modlists that run Engine Fixes and Community Shaders.
// See README.md for the mechanism, the invalidation rule and the verification behind each one.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <MinHook.h>
#include <Windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dbghelp.h>
#include <dxgi.h>

#pragma comment(lib, "dbghelp.lib")

#include <algorithm>
#include <atomic>
#include <intrin.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <new>
#include <string>
#include <map>
#include <unordered_map>
#include <vector>

namespace
{
    std::FILE* logFile = nullptr;

    template <class... Args>
    void Log(std::format_string<Args...> format, Args&&... args)
    {
        if (!logFile) {
            return;
        }
        const auto line = std::format(format, std::forward<Args>(args)...);
        std::fprintf(logFile, "%s\n", line.c_str());
        std::fflush(logFile);
    }

    void OpenLog()
    {
        if (const auto directory = SKSE::log::log_directory()) {
            logFile = _wfopen((*directory / L"PerfFixes.log").c_str(), L"w");
        }
    }

    struct Settings
    {
        bool alphaTest = true;
        bool perFrameStaging = true;
        bool occlusionPlanes = false;
        bool bsxKey = false;
        bool perFrameDedup = false;
        bool bufferDedup = false;
        unsigned probeMaps = 600;
        unsigned verifyStaging = 0;
        unsigned verifyBuffers = 0;
        unsigned gpuTimingFrames = 0;
        unsigned verifyOcclusion = 0;
        unsigned reflectionGate = 0;
        unsigned stateFilter = 0;
        unsigned verifyState = 0;
    };

    // A relative path would make the profile API search the Windows directory, so the ini is resolved
    // against the game's working directory, which is the Data root under a mod manager's virtual tree.
    Settings ReadSettings()
    {
        const auto ini = (std::filesystem::current_path() / L"Data" / L"SKSE" / L"Plugins" / L"PerfFixes.ini").wstring();
        Settings settings;
        settings.alphaTest = GetPrivateProfileIntW(L"Fixes", L"bAlphaTest", 1, ini.c_str()) != 0;
        settings.perFrameStaging = GetPrivateProfileIntW(L"Fixes", L"bPerFrameStaging", 1, ini.c_str()) != 0;
        settings.occlusionPlanes = GetPrivateProfileIntW(L"Fixes", L"bOcclusionPlaneMemo", 0, ini.c_str()) != 0;
        settings.bsxKey = GetPrivateProfileIntW(L"Fixes", L"bCachedBsxKey", 0, ini.c_str()) != 0;
        settings.perFrameDedup = GetPrivateProfileIntW(L"Fixes", L"bPerFrameDedup", 0, ini.c_str()) != 0;
        settings.bufferDedup = GetPrivateProfileIntW(L"Fixes", L"bConstantBufferDedup", 0, ini.c_str()) != 0;
        settings.gpuTimingFrames = GetPrivateProfileIntW(L"Debug", L"iGpuTimingFrames", 0, ini.c_str());
        settings.verifyBuffers = GetPrivateProfileIntW(L"Debug", L"iVerifyBufferDedupEvery", 0, ini.c_str());
        settings.verifyStaging = GetPrivateProfileIntW(L"Debug", L"iVerifyDedupEvery", 0, ini.c_str());
        settings.probeMaps = GetPrivateProfileIntW(L"Debug", L"iProbeMaps", 600, ini.c_str());
        settings.verifyOcclusion = GetPrivateProfileIntW(L"Debug", L"iVerifyOcclusionEvery", 0, ini.c_str());
        settings.reflectionGate = GetPrivateProfileIntW(L"Fixes", L"iUnseenWaterReflections", 0, ini.c_str());
        settings.stateFilter = GetPrivateProfileIntW(L"Fixes", L"iRedundantStateFilter", 0, ini.c_str());
        settings.verifyState = GetPrivateProfileIntW(L"Debug", L"iVerifyStateEvery", 0, ini.c_str());
        return settings;
    }

    Settings settings;

    // Names the module a patched prologue jumps into, or returns an empty string when the prologue
    // carries no jump. Hook libraries emit either a rel32 jmp or an absolute indirect jmp.
    std::string JumpOwner(std::uintptr_t at)
    {
        const auto* code = reinterpret_cast<const std::uint8_t*>(at);
        std::uintptr_t target = 0;
        if (code[0] == 0xE9) {
            target = at + 5 + *reinterpret_cast<const std::int32_t*>(code + 1);
        } else if (code[0] == 0xFF && code[1] == 0x25) {
            target = *reinterpret_cast<const std::uintptr_t*>(at + 6 + *reinterpret_cast<const std::int32_t*>(code + 2));
        } else {
            return {};
        }
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(target), &module)) {
            return "allocated trampoline";
        }
        char name[MAX_PATH]{};
        GetModuleFileNameA(module, name, MAX_PATH);
        return std::filesystem::path(name).filename().string();
    }

    // Engine Fixes forces the alpha-test technique bit on lighting passes so alpha-tested geometry
    // takes the cheaper shader path. Its wrapper calls the original through a hook object that takes a
    // recursive mutex and looks the shader vtable up through the Address Library on every draw; at
    // thousands of passes per frame that overhead alone measured 0.3 to 1.4 ms. This wrapper keeps
    // the same predicate, calls the original through a plain trampoline and resolves the vtable once.
    namespace alpha
    {
        using SetupAndDrawPass = void (*)(RE::BSRenderPass*, std::uint32_t, bool, std::uint32_t);

        constexpr std::uint32_t doAlphaTest = 1u << 20;
        constexpr std::uint32_t techniqueBase = 0x4800002D;
        constexpr std::uint32_t eye = 16;
        constexpr std::uint32_t envMap = 1;
        constexpr std::uint32_t multiLayerParallax = 11;
        constexpr std::uint32_t parallax = 3;

        SetupAndDrawPass original = nullptr;
        std::uintptr_t lightingVtable = 0;

        void Hooked(RE::BSRenderPass* pass, std::uint32_t technique, bool alphaTest, std::uint32_t renderFlags)
        {
            if (alphaTest && pass->shader && *reinterpret_cast<const std::uintptr_t*>(pass->shader) == lightingVtable) {
                const auto subIndex = ((technique - techniqueBase) >> 24) & 0x3F;
                if (subIndex != eye && subIndex != envMap && subIndex != multiLayerParallax && subIndex != parallax) {
                    technique |= doAlphaTest;
                    pass->passEnum = technique;
                }
            }
            original(pass, technique, alphaTest, renderFlags);
        }

        void Install()
        {
            const REL::Relocation<std::uintptr_t> target{ RELOCATION_ID(100854, 107644) };
            // Two wrappers forcing the same bit would be harmless but would keep the slow one in the
            // path; the point is to replace Engine Fixes' copy, so it must be switched off first.
            if (const auto owner = JumpOwner(target.address()); !owner.empty()) {
                Log("alpha test: skipped, SetupAndDrawPass is already hooked by {}; set "
                    "bBSLightingShaderForceAlphaTest = false in EngineFixesCustom.toml",
                    owner);
                return;
            }
            lightingVtable = RE::VTABLE_BSLightingShader[0].address();
            auto* address = reinterpret_cast<void*>(target.address());
            if (MH_CreateHook(address, reinterpret_cast<void*>(&Hooked), reinterpret_cast<void**>(&original)) != MH_OK ||
                MH_EnableHook(address) != MH_OK) {
                Log("alpha test: hook failed");
                return;
            }
            Log("alpha test: installed");
        }
    }

    // Community Shaders keeps a CPU copy of the per-frame constant buffer by reading it back through
    // the pointer that Map(WRITE_DISCARD) returned. That pointer is write-combined upload memory, so
    // the readback is uncached and measured 0.8 to 1.3 ms per frame. This layer sits in the immediate
    // context's vtable, above any detour on the function bodies, and hands the engine a cached staging
    // block instead of the mapped pointer. On Unmap the block is streamed into the mapped memory with
    // plain writes and only then passed down, so every reader below sees cached memory with the exact
    // bytes the GPU receives.
    //
    // Invalidation: the block stands in for the mapping only between one Map(WRITE_DISCARD) of the
    // per-frame buffer and its Unmap. Each Map hands it out again and the engine rewrites it; nothing is
    // served across maps. Other resources, other map types, subresources other than 0 and failed maps
    // pass through untouched.
    namespace gputime
    {
        void Install(void** contextVtable);
    }

    namespace statefilter
    {
        void Install(void** contextVtable);
    }

    namespace staging
    {
        using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
            D3D11_MAPPED_SUBRESOURCE*);
        using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);

        constexpr std::size_t mapSlot = 14;
        constexpr std::size_t unmapSlot = 15;
        constexpr std::uint32_t sentinel = 0xCDCDCDCDu;

        MapFn originalMap = nullptr;
        UnmapFn originalUnmap = nullptr;

        ID3D11Resource* sizedFor = nullptr;
        UINT byteWidth = 0;
        std::byte* block = nullptr;
        UINT capacity = 0;

        ID3D11Resource* mapped = nullptr;
        void* mappedData = nullptr;

        // The same dedup for every dynamic constant buffer on the immediate context: most per-draw buffers are
        // refilled with the bytes they already hold, and each skipped refill saves a driver Map and Unmap. Each
        // buffer gets its own cached block and remembered upload. A tracker object attached to the buffer as
        // private data is released by the runtime when the buffer is destroyed, which forgets its state, so a
        // new buffer created at a recycled address never inherits remembered bytes.
        namespace buffers
        {
            struct Entry
            {
                std::byte* block = nullptr;
                std::byte* last = nullptr;
                UINT size = 0;
                bool eligible = false;
                bool haveLast = false;
                bool mapped = false;
            };

            constexpr GUID trackerGuid{ 0x7c1f4a52, 0x3b8e, 0x4d61, { 0x9a, 0x07, 0x52, 0xe1, 0x6c, 0x2d, 0x8b, 0x40 } };
            constexpr UINT maxSize = 64 * 1024;

            SRWLOCK lock = SRWLOCK_INIT;
            std::unordered_map<ID3D11Resource*, Entry*> table;
            std::unordered_map<UINT, ID3D11Buffer*> readbacks;
            bool on = false;

            std::uint64_t maps = 0;
            std::uint64_t uploads = 0;
            std::uint64_t skipped = 0;
            std::uint64_t invalidated = 0;
            std::uint64_t verified = 0;
            std::uint64_t differed = 0;
            std::uint64_t nextReport = 1'000'000;

            void Free(Entry* entry)
            {
                _aligned_free(entry->block);
                _aligned_free(entry->last);
                delete entry;
            }

            void Forget(ID3D11Resource* resource)
            {
                AcquireSRWLockExclusive(&lock);
                if (const auto it = table.find(resource); it != table.end()) {
                    Free(it->second);
                    table.erase(it);
                }
                ReleaseSRWLockExclusive(&lock);
            }

            struct Tracker final : IUnknown
            {
                std::atomic<ULONG> refs{ 1 };
                ID3D11Resource* key = nullptr;

                HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
                {
                    if (riid == __uuidof(IUnknown)) {
                        *out = static_cast<IUnknown*>(this);
                        AddRef();
                        return S_OK;
                    }
                    *out = nullptr;
                    return E_NOINTERFACE;
                }
                ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
                ULONG STDMETHODCALLTYPE Release() override
                {
                    const auto left = --refs;
                    if (left == 0) {
                        Forget(key);
                        delete this;
                    }
                    return left;
                }
            };

            Entry* Find(ID3D11Resource* resource)
            {
                AcquireSRWLockShared(&lock);
                const auto it = table.find(resource);
                auto* entry = it == table.end() ? nullptr : it->second;
                ReleaseSRWLockShared(&lock);
                return entry;
            }

            Entry* Track(ID3D11Resource* resource)
            {
                auto* entry = new (std::nothrow) Entry{};
                if (!entry) {
                    return nullptr;
                }
                D3D11_RESOURCE_DIMENSION dimension{};
                resource->GetType(&dimension);
                if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
                    D3D11_BUFFER_DESC desc{};
                    static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
                    if (desc.Usage == D3D11_USAGE_DYNAMIC && desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER &&
                        desc.ByteWidth <= maxSize) {
                        entry->block = static_cast<std::byte*>(_aligned_malloc(desc.ByteWidth, 64));
                        entry->last = static_cast<std::byte*>(_aligned_malloc(desc.ByteWidth, 64));
                        if (entry->block && entry->last) {
                            std::memset(entry->block, 0, desc.ByteWidth);
                            entry->size = desc.ByteWidth;
                            entry->eligible = true;
                        }
                    }
                }
                auto* tracker = new (std::nothrow) Tracker{};
                if (!tracker) {
                    Free(entry);
                    return nullptr;
                }
                tracker->key = resource;
                AcquireSRWLockExclusive(&lock);
                table[resource] = entry;
                ReleaseSRWLockExclusive(&lock);
                if (FAILED(resource->SetPrivateDataInterface(trackerGuid, tracker))) {
                    Forget(resource);
                    tracker->key = nullptr;
                    tracker->Release();
                    return nullptr;
                }
                tracker->Release();
                return entry;
            }

            void Invalidate(ID3D11Resource* resource)
            {
                if (auto* entry = Find(resource); entry && entry->haveLast) {
                    entry->haveLast = false;
                    ++invalidated;
                }
            }

            void InvalidateAll()
            {
                AcquireSRWLockShared(&lock);
                for (auto& [resource, entry] : table) {
                    if (entry->haveLast) {
                        entry->haveLast = false;
                        ++invalidated;
                    }
                }
                ReleaseSRWLockShared(&lock);
            }

            void Report()
            {
                SYSTEMTIME t;
                GetLocalTime(&t);
                Log("buffer dedup: [{:02}:{:02}:{:02}] {} maps, {} uploaded, {} skipped, {} invalidations, {} buffers, {} "
                    "skips verified on the GPU, {} differed",
                    t.wHour, t.wMinute, t.wSecond, maps, uploads, skipped, invalidated, table.size(), verified, differed);
            }
        }


        // Dedup mode: the engine's Map is answered from the block without touching the driver, and the
        // upload happens at Unmap only when the bytes differ from the last upload. A skipped upload leaves
        // the GPU buffer holding exactly those bytes, and Community Shaders' CPU copy was taken from the
        // same upload, so both stay equal to what a real Map/Unmap would have produced. Anything else
        // that can write the buffer (another map type, a copy or update into it, a command list) drops
        // the remembered bytes so the next Unmap uploads.
        using CopyResourceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
        using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
            ID3D11Resource*, UINT, const D3D11_BOX*);
        using UpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*,
            const void*, UINT, UINT);
        using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

        constexpr std::size_t copyRegionSlot = 46;
        constexpr std::size_t copyResourceSlot = 47;
        constexpr std::size_t updateSlot = 48;
        constexpr std::size_t executeSlot = 58;

        CopyResourceFn originalCopyResource = nullptr;
        CopyRegionFn originalCopyRegion = nullptr;
        UpdateFn originalUpdate = nullptr;
        ExecuteFn originalExecute = nullptr;

        ID3D11DeviceContext* immediate = nullptr;
        bool dedup = false;
        bool deferred = false;
        std::vector<std::byte> last;
        bool haveLast = false;
        ID3D11Buffer* readback = nullptr;

        std::uint64_t maps = 0;
        std::uint64_t uploads = 0;
        std::uint64_t skipped = 0;
        std::uint64_t invalidated = 0;
        std::uint64_t verified = 0;
        std::uint64_t differed = 0;
        std::uint64_t nextReport = 100'000;

        void Report()
        {
            SYSTEMTIME t;
            GetLocalTime(&t);
            Log("dedup: [{:02}:{:02}:{:02}] {} maps, {} uploaded, {} skipped, {} invalidations, {} skips verified on the "
                "GPU, {} differed",
                t.wHour, t.wMinute, t.wSecond, maps, uploads, skipped, invalidated, verified, differed);
        }

        void Invalidate(ID3D11Resource* resource)
        {
            if (haveLast && resource && resource == sizedFor) {
                haveLast = false;
                ++invalidated;
            }
        }

        void STDMETHODCALLTYPE CopyResource(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src)
        {
            Invalidate(dst);
            if (buffers::on) {
                buffers::Invalidate(dst);
            }
            originalCopyResource(context, dst, src);
        }

        void STDMETHODCALLTYPE CopyRegion(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub, UINT x, UINT y,
            UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box)
        {
            Invalidate(dst);
            if (buffers::on) {
                buffers::Invalidate(dst);
            }
            originalCopyRegion(context, dst, sub, x, y, z, src, srcSub, box);
        }

        void STDMETHODCALLTYPE Update(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box,
            const void* data, UINT rowPitch, UINT depthPitch)
        {
            Invalidate(dst);
            if (buffers::on) {
                buffers::Invalidate(dst);
            }
            originalUpdate(context, dst, sub, box, data, rowPitch, depthPitch);
        }

        void STDMETHODCALLTYPE Execute(ID3D11DeviceContext* context, ID3D11CommandList* list, BOOL restore)
        {
            if (haveLast) {
                haveLast = false;
                ++invalidated;
            }
            if (buffers::on) {
                buffers::InvalidateAll();
            }
            originalExecute(context, list, restore);
        }

        // Reads the live GPU buffer back through a staging copy and compares it with the bytes a skipped
        // upload assumed were there. It stalls the pipeline, so it only runs every Nth skip.
        void VerifySkip(ID3D11DeviceContext* context, ID3D11Resource* resource)
        {
            if (!readback) {
                ID3D11Device* device = nullptr;
                context->GetDevice(&device);
                D3D11_BUFFER_DESC desc{ byteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
                if (!device || FAILED(device->CreateBuffer(&desc, nullptr, &readback))) {
                    readback = nullptr;
                }
                if (device) {
                    device->Release();
                }
                if (!readback) {
                    Log("dedup: no readback buffer, skips are not verified");
                    return;
                }
            }
            originalCopyResource(context, readback, resource);
            D3D11_MAPPED_SUBRESOURCE view{};
            if (FAILED(originalMap(context, readback, 0, D3D11_MAP_READ, 0, &view))) {
                return;
            }
            ++verified;
            if (std::memcmp(view.pData, block, byteWidth) != 0) {
                if (++differed <= 8) {
                    const auto* gpu = static_cast<const std::byte*>(view.pData);
                    std::size_t at = 0;
                    while (at < byteWidth && gpu[at] == block[at]) {
                        ++at;
                    }
                    Log("dedup: skip {} differs from the GPU buffer at byte {}", skipped, at);
                }
            }
            originalUnmap(context, readback, 0);
        }

        // The probe checks that the engine rewrites the whole buffer on every map. Words it leaves
        // alone are restored from the previous contents, so the probe never changes what the GPU sees.
        unsigned probeLeft = 0;
        std::vector<std::byte> shadow;
        std::size_t probed = 0;
        std::size_t maxUnwritten = 0;
        std::size_t firstUnwritten = SIZE_MAX;
        std::size_t lastUnwritten = 0;

        ID3D11Buffer* PerFrameBuffer()
        {
            static const REL::Relocation<ID3D11Buffer**> buffer{ RELOCATION_ID(524768, 411384) };
            return *buffer;
        }

        bool Size(ID3D11Resource* resource)
        {
            if (resource == sizedFor) {
                return block != nullptr;
            }
            D3D11_BUFFER_DESC desc{};
            static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
            if (desc.ByteWidth > capacity) {
                _aligned_free(block);
                block = static_cast<std::byte*>(_aligned_malloc(desc.ByteWidth, 64));
                capacity = block ? desc.ByteWidth : 0;
                if (block) {
                    std::memset(block, 0, capacity);
                }
            }
            sizedFor = resource;
            byteWidth = desc.ByteWidth;
            haveLast = false;
            Log("staging: per-frame buffer is {} bytes", byteWidth);
            return block != nullptr;
        }

        // Reads a live GPU buffer back through a staging copy of the same size and compares it with the bytes a
        // skipped upload assumed were there. It stalls the pipeline, so it only runs every Nth skip.
        void VerifyBytes(ID3D11DeviceContext* context, ID3D11Resource* resource, const std::byte* expected, UINT size,
            std::uint64_t& verifiedCount, std::uint64_t& differedCount, const char* what)
        {
            auto& readbackBuffer = buffers::readbacks[size];
            if (!readbackBuffer) {
                ID3D11Device* device = nullptr;
                context->GetDevice(&device);
                D3D11_BUFFER_DESC desc{ size, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
                if (!device || FAILED(device->CreateBuffer(&desc, nullptr, &readbackBuffer))) {
                    readbackBuffer = nullptr;
                }
                if (device) {
                    device->Release();
                }
                if (!readbackBuffer) {
                    return;
                }
            }
            originalCopyResource(context, readbackBuffer, resource);
            D3D11_MAPPED_SUBRESOURCE view{};
            if (FAILED(originalMap(context, readbackBuffer, 0, D3D11_MAP_READ, 0, &view))) {
                return;
            }
            ++verifiedCount;
            if (std::memcmp(view.pData, expected, size) != 0 && ++differedCount <= 8) {
                const auto* gpu = static_cast<const std::byte*>(view.pData);
                UINT at = 0;
                while (at < size && gpu[at] == expected[at]) {
                    ++at;
                }
                Log("{}: a skipped upload differs from the GPU buffer at byte {} of {}", what, at, size);
            }
            originalUnmap(context, readbackBuffer, 0);
        }

        HRESULT STDMETHODCALLTYPE Map(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource,
            D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out)
        {
            if (dedup && context == immediate && out && subresource == 0 && type == D3D11_MAP_WRITE_DISCARD && !mapped &&
                resource == PerFrameBuffer() && Size(resource)) {
                if (probeLeft) {
                    shadow.assign(block, block + byteWidth);
                    std::fill_n(reinterpret_cast<std::uint32_t*>(block), byteWidth / 4, sentinel);
                }
                mapped = resource;
                deferred = true;
                out->pData = block;
                out->RowPitch = byteWidth;
                out->DepthPitch = byteWidth;
                return S_OK;
            }
            if (buffers::on && context == immediate && out && subresource == 0 && type == D3D11_MAP_WRITE_DISCARD &&
                resource != PerFrameBuffer()) {
                auto* entry = buffers::Find(resource);
                if (!entry) {
                    entry = buffers::Track(resource);
                }
                if (entry && entry->eligible && !entry->mapped) {
                    entry->mapped = true;
                    out->pData = entry->block;
                    out->RowPitch = entry->size;
                    out->DepthPitch = entry->size;
                    return S_OK;
                }
            }
            const auto result = originalMap(context, resource, subresource, type, flags, out);
            if (dedup && resource == sizedFor && SUCCEEDED(result)) {
                Invalidate(resource);
            }
            if (buffers::on && SUCCEEDED(result)) {
                buffers::Invalidate(resource);
            }
            if (dedup || FAILED(result) || !out || subresource != 0 || type != D3D11_MAP_WRITE_DISCARD || mapped ||
                resource != PerFrameBuffer() || !Size(resource)) {
                return result;
            }
            if (probeLeft) {
                shadow.assign(block, block + byteWidth);
                std::fill_n(reinterpret_cast<std::uint32_t*>(block), byteWidth / 4, sentinel);
            }
            mapped = resource;
            mappedData = out->pData;
            out->pData = block;
            return result;
        }

        void Probe()
        {
            const auto* words = reinterpret_cast<std::uint32_t*>(block);
            std::size_t unwritten = 0;
            for (std::size_t i = 0; i < byteWidth / 4; ++i) {
                if (words[i] == sentinel) {
                    ++unwritten;
                    firstUnwritten = std::min(firstUnwritten, i * 4);
                    lastUnwritten = std::max(lastUnwritten, i * 4 + 4);
                    std::memcpy(block + i * 4, shadow.data() + i * 4, 4);
                }
            }
            maxUnwritten = std::max(maxUnwritten, unwritten);
            ++probed;
            if (--probeLeft == 0) {
                if (maxUnwritten == 0) {
                    Log("staging: probe of {} maps, every word rewritten on every map", probed);
                } else {
                    Log("staging: probe of {} maps, up to {} words left unwritten in bytes [{}, {})", probed,
                        maxUnwritten, firstUnwritten, lastUnwritten);
                }
            }
        }

        void STDMETHODCALLTYPE Unmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource)
        {
            if (buffers::on && context == immediate && subresource == 0) {
                if (auto* entry = buffers::Find(resource); entry && entry->mapped) {
                    entry->mapped = false;
                    ++buffers::maps;
                    if (entry->haveLast && std::memcmp(entry->block, entry->last, entry->size) == 0) {
                        ++buffers::skipped;
                        if (settings.verifyBuffers && buffers::skipped % settings.verifyBuffers == 0) {
                            VerifyBytes(context, resource, entry->block, entry->size, buffers::verified, buffers::differed,
                                "buffer dedup");
                        }
                    } else {
                        D3D11_MAPPED_SUBRESOURCE view{};
                        if (FAILED(originalMap(context, resource, 0, D3D11_MAP_WRITE_DISCARD, 0, &view))) {
                            entry->haveLast = false;
                            return;
                        }
                        std::memcpy(view.pData, entry->block, entry->size);
                        originalUnmap(context, resource, 0);
                        std::memcpy(entry->last, entry->block, entry->size);
                        entry->haveLast = true;
                        ++buffers::uploads;
                    }
                    if (buffers::maps >= buffers::nextReport) {
                        buffers::nextReport += 1'000'000;
                        buffers::Report();
                    }
                    return;
                }
            }
            if (deferred && resource == mapped && subresource == 0 && context == immediate) {
                if (probeLeft) {
                    Probe();
                }
                mapped = nullptr;
                deferred = false;
                ++maps;
                if (haveLast && std::memcmp(block, last.data(), byteWidth) == 0) {
                    ++skipped;
                    if (settings.verifyStaging && skipped % settings.verifyStaging == 0) {
                        VerifySkip(context, resource);
                    }
                } else {
                    // Community Shaders records the mapping in its Map hook and copies the frame constants out
                    // of it in its Unmap hook, so the real Map goes through the chain and the view it reads
                    // points at the cached block once the bytes are in the GPU memory.
                    D3D11_MAPPED_SUBRESOURCE view{};
                    if (FAILED(originalMap(context, resource, 0, D3D11_MAP_WRITE_DISCARD, 0, &view))) {
                        haveLast = false;
                        return;
                    }
                    std::memcpy(view.pData, block, byteWidth);
                    view.pData = block;
                    originalUnmap(context, resource, 0);
                    last.assign(block, block + byteWidth);
                    haveLast = true;
                    ++uploads;
                }
                if (maps >= nextReport) {
                    nextReport += 500'000;
                    Report();
                }
                return;
            }
            if (mapped && resource == mapped && subresource == 0) {
                if (probeLeft) {
                    Probe();
                }
                std::memcpy(mappedData, block, byteWidth);
                mapped = nullptr;
                mappedData = nullptr;
            }
            originalUnmap(context, resource, subresource);
        }

        bool Patch(void** vtable, std::size_t slot, void* hook, void** original)
        {
            DWORD protection = 0;
            if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &protection)) {
                return false;
            }
            *original = vtable[slot];
            vtable[slot] = hook;
            VirtualProtect(&vtable[slot], sizeof(void*), protection, &protection);
            return true;
        }

        void Install()
        {
            const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            auto* context = renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
            if (!context) {
                Log("staging: no immediate context");
                return;
            }
            probeLeft = settings.probeMaps;
            immediate = context;
            auto** vtable = *reinterpret_cast<void***>(context);
            // The invalidation hooks go in before dedup is switched on, so no write into the buffer can
            // land between a remembered upload and the first check.
            if (settings.perFrameDedup) {
                if (!Patch(vtable, copyRegionSlot, reinterpret_cast<void*>(&CopyRegion), reinterpret_cast<void**>(&originalCopyRegion)) ||
                    !Patch(vtable, copyResourceSlot, reinterpret_cast<void*>(&CopyResource), reinterpret_cast<void**>(&originalCopyResource)) ||
                    !Patch(vtable, updateSlot, reinterpret_cast<void*>(&Update), reinterpret_cast<void**>(&originalUpdate)) ||
                    !Patch(vtable, executeSlot, reinterpret_cast<void*>(&Execute), reinterpret_cast<void**>(&originalExecute))) {
                    Log("dedup: invalidation hooks failed, dedup stays off");
                } else {
                    dedup = true;
                    buffers::on = settings.bufferDedup;
                }
            }
            // Unmap goes first: a staged Map whose Unmap still went straight down would drop a frame's
            // constants.
            if (!Patch(vtable, unmapSlot, reinterpret_cast<void*>(&Unmap), reinterpret_cast<void**>(&originalUnmap)) ||
                !Patch(vtable, mapSlot, reinterpret_cast<void*>(&Map), reinterpret_cast<void**>(&originalMap))) {
                Log("staging: vtable patch failed");
                return;
            }
            if (settings.gpuTimingFrames) {
                gputime::Install(vtable);
            }
            if (settings.stateFilter) {
                statefilter::Install(vtable);
            }
            Log("staging: installed above {} / {}{}", JumpOwner(reinterpret_cast<std::uintptr_t>(originalMap)),
                JumpOwner(reinterpret_cast<std::uintptr_t>(originalUnmap)), dedup ? (buffers::on ? ", dedup on for the per-frame and every dynamic constant buffer" : ", dedup on") : "");
        }
    }


    // Diagnostic only: GPU time per render pass. A timestamp query is issued at every render-target switch,
    // at every named event Community Shaders opens or closes, and at Present; the GPU time from one mark to the
    // next is charged to the label that was current at the first one. Results are read three frames late so the
    // CPU never waits for them. A label is the innermost named event, or for unnamed engine passes the code
    // address that switched render targets (an RVA for the game, resolved later with the Address Library).
    namespace gputime
    {
        using SetTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
            ID3D11DepthStencilView*);
        using SetTargetsUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
            ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
        using BeginEventFn = INT(STDMETHODCALLTYPE*)(ID3DUserDefinedAnnotation*, LPCWSTR);
        using EndEventFn = INT(STDMETHODCALLTYPE*)(ID3DUserDefinedAnnotation*);
        using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);

        constexpr std::size_t framesInFlight = 4;
        constexpr std::size_t maxMarks = 2048;

        SetTargetsFn originalSetTargets = nullptr;
        SetTargetsUavFn originalSetTargetsUav = nullptr;
        BeginEventFn originalBeginEvent = nullptr;
        EndEventFn originalEndEvent = nullptr;
        PresentFn originalPresent = nullptr;

        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;

        struct Frame
        {
            ID3D11Query* disjoint = nullptr;
            std::vector<ID3D11Query*> queries;
            std::vector<std::uint32_t> labels;
            std::size_t used = 0;
            bool pending = false;
        };
        Frame frames[framesInFlight];
        std::size_t current = 0;

        std::vector<std::string> labelNames;
        std::unordered_map<std::string, std::uint32_t> labelIds;
        std::unordered_map<std::uintptr_t, std::uint32_t> addressIds;
        std::vector<std::uint32_t> eventStack;
        std::vector<double> totals;
        std::vector<std::uint64_t> hits;
        double frameTotal = 0;
        std::uint64_t measured = 0;
        std::uint64_t dropped = 0;
        bool active = false;

        std::uint32_t Label(const std::string& name)
        {
            if (const auto it = labelIds.find(name); it != labelIds.end()) {
                return it->second;
            }
            const auto id = static_cast<std::uint32_t>(labelNames.size());
            labelNames.push_back(name);
            labelIds.emplace(name, id);
            totals.push_back(0);
            hits.push_back(0);
            return id;
        }

        std::string Describe(std::uintptr_t address)
        {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(address), &module)) {
                return std::format("0x{:x}", address);
            }
            char path[MAX_PATH]{};
            GetModuleFileNameA(module, path, MAX_PATH);
            const auto name = std::filesystem::path(path).filename().string();
            const auto offset = address - reinterpret_cast<std::uintptr_t>(module);
            if (module == GetModuleHandleW(nullptr)) {
                return std::format("rva:0x{:x}", offset);
            }
            alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256]{};
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            if (SymFromAddr(GetCurrentProcess(), address, &displacement, symbol)) {
                return std::format("{}!{}", name, symbol->Name);
            }
            return std::format("{}+0x{:x}", name, offset);
        }

        std::uint32_t AddressLabel(std::uintptr_t address)
        {
            if (const auto it = addressIds.find(address); it != addressIds.end()) {
                return it->second;
            }
            const auto id = Label(Describe(address));
            addressIds.emplace(address, id);
            return id;
        }

        void Mark(std::uint32_t label)
        {
            auto& frame = frames[current];
            if (!active || frame.used >= maxMarks) {
                return;
            }
            if (frame.used == frame.queries.size()) {
                D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP, 0 };
                ID3D11Query* query = nullptr;
                if (FAILED(device->CreateQuery(&desc, &query))) {
                    return;
                }
                frame.queries.push_back(query);
                frame.labels.push_back(0);
            }
            context->End(frame.queries[frame.used]);
            frame.labels[frame.used] = label;
            ++frame.used;
        }

        // The engine switches render targets through one shared helper, so the immediate caller says nothing; the
        // label is the chain of the next return addresses above it.
        std::unordered_map<std::uint64_t, std::uint32_t> chainIds;

        std::uint32_t ChainLabel()
        {
            static const auto game = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
            static const auto gameEnd = game + REL::Module::get().segment(REL::Segment::textx).offset() +
                                        REL::Module::get().segment(REL::Segment::textx).size();
            void* stack[48]{};
            const auto depth = RtlCaptureStackBackTrace(1, 48, stack, nullptr);
            // The first game frame is the shared target-switch helper; the game frames above it name the pass, and
            // the render stage that owns it sits several frames up, so ten are kept.
            std::uintptr_t picked[10]{};
            int found = 0;
            bool helper = false;
            for (USHORT i = 0; i < depth && found < 10; ++i) {
                const auto address = reinterpret_cast<std::uintptr_t>(stack[i]);
                if (address < game || address >= gameEnd) {
                    continue;
                }
                if (!helper) {
                    helper = true;
                    continue;
                }
                picked[found++] = address;
            }
            std::uint64_t key = 1469598103934665603ull;
            for (const auto address : picked) {
                key = (key ^ address) * 1099511628211ull;
            }
            if (const auto it = chainIds.find(key); it != chainIds.end()) {
                return it->second;
            }
            std::string text;
            for (int i = 0; i < found; ++i) {
                text += (i ? " < " : "") + labelNames[AddressLabel(picked[i])];
            }
            const auto id = Label(text.empty() ? std::string("(no game caller)") : text);
            chainIds.emplace(key, id);
            return id;
        }

        std::uint32_t PassLabel(std::uintptr_t)
        {
            const auto site = ChainLabel();
            if (eventStack.empty()) {
                return site;
            }
            return Label(labelNames[eventStack.back()] + " / " + labelNames[site]);
        }

        void STDMETHODCALLTYPE SetTargets(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* views,
            ID3D11DepthStencilView* depth)
        {
            if (ctx == context) {
                Mark(PassLabel(reinterpret_cast<std::uintptr_t>(_ReturnAddress())));
            }
            originalSetTargets(ctx, count, views, depth);
        }

        void STDMETHODCALLTYPE SetTargetsUav(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* views,
            ID3D11DepthStencilView* depth, UINT uavStart, UINT uavCount, ID3D11UnorderedAccessView* const* uavs,
            const UINT* initial)
        {
            if (ctx == context) {
                Mark(PassLabel(reinterpret_cast<std::uintptr_t>(_ReturnAddress())));
            }
            originalSetTargetsUav(ctx, count, views, depth, uavStart, uavCount, uavs, initial);
        }

        INT STDMETHODCALLTYPE BeginEvent(ID3DUserDefinedAnnotation* annotation, LPCWSTR name)
        {
            std::string text;
            for (const auto* c = name; c && *c && text.size() < 80; ++c) {
                text.push_back(*c < 128 ? static_cast<char>(*c) : '?');
            }
            const auto id = Label(eventStack.empty() ? text : labelNames[eventStack.back()] + " > " + text);
            eventStack.push_back(id);
            Mark(id);
            return originalBeginEvent(annotation, name);
        }

        INT STDMETHODCALLTYPE EndEvent(ID3DUserDefinedAnnotation* annotation)
        {
            if (!eventStack.empty()) {
                eventStack.pop_back();
            }
            Mark(eventStack.empty() ? Label("(between named events)") : eventStack.back());
            return originalEndEvent(annotation);
        }

        void Collect(Frame& frame)
        {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
            if (context->GetData(frame.disjoint, &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                disjoint.Disjoint || frame.used < 2) {
                ++dropped;
                return;
            }
            std::vector<UINT64> stamps(frame.used);
            for (std::size_t i = 0; i < frame.used; ++i) {
                if (context->GetData(frame.queries[i], &stamps[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                    ++dropped;
                    return;
                }
            }
            const double toMs = 1000.0 / static_cast<double>(disjoint.Frequency);
            for (std::size_t i = 0; i + 1 < frame.used; ++i) {
                const double ms = static_cast<double>(stamps[i + 1] - stamps[i]) * toMs;
                totals[frame.labels[i]] += ms;
                ++hits[frame.labels[i]];
            }
            frameTotal += static_cast<double>(stamps[frame.used - 1] - stamps[0]) * toMs;
            ++measured;
        }

        void Report()
        {
            SYSTEMTIME t;
            GetLocalTime(&t);
            std::vector<std::uint32_t> order(totals.size());
            for (std::uint32_t i = 0; i < order.size(); ++i) {
                order[i] = i;
            }
            std::sort(order.begin(), order.end(), [](auto x, auto y) { return totals[x] > totals[y]; });
            Log("gpu: [{:02}:{:02}:{:02}] {} frames measured, {} dropped, GPU {:.3f} ms per frame from first to last mark",
                t.wHour, t.wMinute, t.wSecond, measured, dropped, frameTotal / static_cast<double>(measured ? measured : 1));
            for (std::size_t i = 0; i < order.size() && i < 250; ++i) {
                const auto id = order[i];
                if (totals[id] <= 0) {
                    break;
                }
                Log("gpu:   {:.3f} ms/frame  {:.1f}x  {}", totals[id] / static_cast<double>(measured), static_cast<double>(hits[id]) / static_cast<double>(measured), labelNames[id]);
            }
            std::fill(totals.begin(), totals.end(), 0.0);
            std::fill(hits.begin(), hits.end(), 0);
            frameTotal = 0;
            measured = 0;
            dropped = 0;
        }

        HRESULT STDMETHODCALLTYPE Present(IDXGISwapChain* chain, UINT interval, UINT flags)
        {
            auto& frame = frames[current];
            if (active) {
                Mark(Label("(present)"));
                context->End(frame.disjoint);
                frame.pending = true;
            }
            const auto result = originalPresent(chain, interval, flags);
            current = (current + 1) % framesInFlight;
            auto& next = frames[current];
            if (next.pending) {
                Collect(next);
                next.pending = false;
                if (measured >= settings.gpuTimingFrames) {
                    Report();
                }
            }
            next.used = 0;
            if (active) {
                context->Begin(next.disjoint);
                Mark(Label("(frame start)"));
            }
            return result;
        }

        void Install(void** contextVtable)
        {
            const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            if (!renderer) {
                return;
            }
            context = reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context);
            auto* chain = reinterpret_cast<IDXGISwapChain*>(renderer->GetRuntimeData().renderWindows[0].swapChain);
            if (!context || !chain) {
                Log("gpu: no context or swap chain");
                return;
            }
            context->GetDevice(&device);
            for (auto& frame : frames) {
                D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
                if (FAILED(device->CreateQuery(&desc, &frame.disjoint))) {
                    Log("gpu: no disjoint query");
                    return;
                }
            }
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            SymInitialize(GetCurrentProcess(), nullptr, TRUE);
            ID3DUserDefinedAnnotation* annotation = nullptr;
            context->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), reinterpret_cast<void**>(&annotation));
            auto** chainVtable = *reinterpret_cast<void***>(chain);
            if (!staging::Patch(contextVtable, 33, reinterpret_cast<void*>(&SetTargets), reinterpret_cast<void**>(&originalSetTargets)) ||
                !staging::Patch(contextVtable, 34, reinterpret_cast<void*>(&SetTargetsUav), reinterpret_cast<void**>(&originalSetTargetsUav)) ||
                !staging::Patch(chainVtable, 8, reinterpret_cast<void*>(&Present), reinterpret_cast<void**>(&originalPresent))) {
                Log("gpu: patch failed");
                return;
            }
            if (annotation) {
                auto** annotationVtable = *reinterpret_cast<void***>(annotation);
                staging::Patch(annotationVtable, 3, reinterpret_cast<void*>(&BeginEvent), reinterpret_cast<void**>(&originalBeginEvent));
                staging::Patch(annotationVtable, 4, reinterpret_cast<void*>(&EndEvent), reinterpret_cast<void**>(&originalEndEvent));
                annotation->Release();
            }
            active = true;
            Log("gpu: pass timing on, report every {} frames, named events {}", settings.gpuTimingFrames,
                annotation ? "hooked" : "unavailable");
        }
    }

    // The engine, Community Shaders and other plugins each bind their own state per draw, so the immediate
    // context receives many binds that set a slot to the object already in it. Mode 1 counts them per call
    // type; mode 2 drops a bind whose whole range already holds the same objects, so the state the driver sees
    // at every draw is unchanged. The shadow copy is forgotten wherever D3D11 can change bindings on its own:
    // binding render targets or UAVs unbinds shader resources, stream-out targets unbind input buffers, and
    // ClearState, command lists and context-state swaps replace everything. A bind that reaches the driver
    // without passing the vtable would make the copy stale, so iVerifyStateEvery reads the whole live state
    // back at every Nth dropped bind and compares it with the copy.
    namespace statefilter
    {
        enum Kind : unsigned { kVsCb, kPsSrv, kPsShader, kPsSampler, kVsShader, kPsCb, kLayout, kVb, kIb, kTopology,
            kVsSrv, kVsSampler, kBlend, kDepth, kRaster, kKinds };
        constexpr const char* names[kKinds] = { "VS cb", "PS srv", "PS shader", "PS sampler", "VS shader", "PS cb",
            "layout", "vb", "ib", "topology", "VS srv", "VS sampler", "blend", "depth", "raster" };

        ID3D11DeviceContext* immediate = nullptr;
        bool filtering = false;
        std::uint64_t calls[kKinds]{};
        std::uint64_t same[kKinds]{};
        std::uint64_t frames = 0;
        std::uint64_t draws = 0;
        std::uint64_t checked = 0;
        std::uint64_t mismatched = 0;
        std::uint64_t invalidations = 0;

        void Dropped(ID3D11DeviceContext* context);

        template <class T>
        T* Unknown()
        {
            return reinterpret_cast<T*>(std::uintptr_t{ 1 });
        }

        template <std::size_t Slot, Kind K, class T, std::size_t N>
        struct Ranged
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, T* const*);
            static inline Fn original = nullptr;
            static inline T* cache[N]{};

            static void Forget() { std::fill(std::begin(cache), std::end(cache), Unknown<T>()); }

            static void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, UINT start, UINT count, T* const* items)
            {
                if (context == immediate) {
                    if (items && count && start + count <= N) {
                        ++calls[K];
                        if (std::equal(items, items + count, cache + start)) {
                            ++same[K];
                            if (filtering) {
                                Dropped(context);
                                return;
                            }
                        }
                        std::copy(items, items + count, cache + start);
                    } else {
                        Forget();
                    }
                }
                original(context, start, count, items);
            }
        };

        using VsCb = Ranged<7, kVsCb, ID3D11Buffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT>;
        using PsSrv = Ranged<8, kPsSrv, ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>;
        using PsSampler = Ranged<10, kPsSampler, ID3D11SamplerState, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT>;
        using PsCb = Ranged<16, kPsCb, ID3D11Buffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT>;
        using VsSrv = Ranged<25, kVsSrv, ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>;
        using VsSampler = Ranged<26, kVsSampler, ID3D11SamplerState, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT>;

        template <std::size_t Slot, Kind K, class T>
        struct Shader
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, T*, ID3D11ClassInstance* const*, UINT);
            static inline Fn original = nullptr;
            static inline T* cache = nullptr;

            static void Forget() { cache = Unknown<T>(); }

            static void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, T* shader, ID3D11ClassInstance* const* instances, UINT count)
            {
                if (context == immediate) {
                    if (count == 0) {
                        ++calls[K];
                        if (shader == cache) {
                            ++same[K];
                            if (filtering) {
                                Dropped(context);
                                return;
                            }
                        }
                        cache = shader;
                    } else {
                        Forget();
                    }
                }
                original(context, shader, instances, count);
            }
        };

        using PsShader = Shader<9, kPsShader, ID3D11PixelShader>;
        using VsShader = Shader<11, kVsShader, ID3D11VertexShader>;

        // One-object binds: input layout, rasterizer state.
        template <std::size_t Slot, Kind K, class T>
        struct Single
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, T*);
            static inline Fn original = nullptr;
            static inline T* cache = nullptr;

            static void Forget() { cache = Unknown<T>(); }

            static void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, T* object)
            {
                if (context == immediate) {
                    ++calls[K];
                    if (object == cache) {
                        ++same[K];
                        if (filtering) {
                            Dropped(context);
                            return;
                        }
                    }
                    cache = object;
                }
                original(context, object);
            }
        };

        using Layout = Single<17, kLayout, ID3D11InputLayout>;
        using Raster = Single<43, kRaster, ID3D11RasterizerState>;

        namespace topology
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY);
            Fn original = nullptr;
            int cache = -1;

            void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, D3D11_PRIMITIVE_TOPOLOGY value)
            {
                if (context == immediate) {
                    ++calls[kTopology];
                    if (static_cast<int>(value) == cache) {
                        ++same[kTopology];
                        if (filtering) {
                            Dropped(context);
                            return;
                        }
                    }
                    cache = static_cast<int>(value);
                }
                original(context, value);
            }
        }

        namespace ib
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT);
            Fn original = nullptr;
            ID3D11Buffer* buffer = nullptr;
            DXGI_FORMAT format{};
            UINT offset = 0;
            bool known = false;

            void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, ID3D11Buffer* b, DXGI_FORMAT f, UINT o)
            {
                if (context == immediate) {
                    ++calls[kIb];
                    if (known && b == buffer && f == format && o == offset) {
                        ++same[kIb];
                        if (filtering) {
                            Dropped(context);
                            return;
                        }
                    }
                    buffer = b;
                    format = f;
                    offset = o;
                    known = true;
                }
                original(context, b, f, o);
            }
        }

        namespace vb
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
            constexpr std::size_t N = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
            Fn original = nullptr;
            ID3D11Buffer* buffers[N]{};
            UINT strides[N]{};
            UINT offsets[N]{};

            void Forget() { std::fill(std::begin(buffers), std::end(buffers), Unknown<ID3D11Buffer>()); }

            void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer* const* b,
                const UINT* s, const UINT* o)
            {
                if (context == immediate) {
                    if (b && s && o && count && start + count <= N) {
                        ++calls[kVb];
                        if (std::equal(b, b + count, buffers + start) && std::equal(s, s + count, strides + start) &&
                            std::equal(o, o + count, offsets + start)) {
                            ++same[kVb];
                            if (filtering) {
                                Dropped(context);
                                return;
                            }
                        }
                        std::copy(b, b + count, buffers + start);
                        std::copy(s, s + count, strides + start);
                        std::copy(o, o + count, offsets + start);
                    } else {
                        Forget();
                    }
                }
                original(context, start, count, b, s, o);
            }
        }

        namespace blend
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
            Fn original = nullptr;
            ID3D11BlendState* state = nullptr;
            FLOAT factor[4]{};
            UINT mask = 0;
            bool known = false;

            void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, ID3D11BlendState* b, const FLOAT f[4], UINT m)
            {
                if (context == immediate) {
                    ++calls[kBlend];
                    // A null factor means all ones.
                    const FLOAT ones[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
                    const FLOAT* use = f ? f : ones;
                    if (known && b == state && m == mask && std::memcmp(use, factor, sizeof(factor)) == 0) {
                        ++same[kBlend];
                        if (filtering) {
                            Dropped(context);
                            return;
                        }
                    }
                    state = b;
                    mask = m;
                    std::memcpy(factor, use, sizeof(factor));
                    known = true;
                }
                original(context, b, f, m);
            }
        }

        namespace depth
        {
            using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
            Fn original = nullptr;
            ID3D11DepthStencilState* state = nullptr;
            UINT ref = 0;
            bool known = false;

            void STDMETHODCALLTYPE Hook(ID3D11DeviceContext* context, ID3D11DepthStencilState* d, UINT r)
            {
                if (context == immediate) {
                    ++calls[kDepth];
                    if (known && d == state && r == ref) {
                        ++same[kDepth];
                        if (filtering) {
                            Dropped(context);
                            return;
                        }
                    }
                    state = d;
                    ref = r;
                    known = true;
                }
                original(context, d, r);
            }
        }

        void ForgetResources()
        {
            PsSrv::Forget();
            VsSrv::Forget();
        }

        void ForgetAll()
        {
            ++invalidations;
            VsCb::Forget();
            PsCb::Forget();
            PsSrv::Forget();
            VsSrv::Forget();
            PsSampler::Forget();
            VsSampler::Forget();
            PsShader::Forget();
            VsShader::Forget();
            Layout::Forget();
            Raster::Forget();
            topology::cache = -1;
            ib::known = false;
            vb::Forget();
            blend::known = false;
            depth::known = false;
        }

        using SetTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
        using SetTargetsUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
            ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
        using CsUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
        using SoFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11Buffer* const*, const UINT*);
        using ClearFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
        using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
        using Cb1Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
        using SwapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3DDeviceContextState*, ID3DDeviceContextState**);
        using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);

        SetTargetsFn originalSetTargets = nullptr;
        SetTargetsUavFn originalSetTargetsUav = nullptr;
        CsUavFn originalCsUav = nullptr;
        SoFn originalSo = nullptr;
        ClearFn originalClear = nullptr;
        ExecuteFn originalExecute = nullptr;
        Cb1Fn originalVsCb1 = nullptr;
        Cb1Fn originalPsCb1 = nullptr;
        SwapFn originalSwap = nullptr;
        PresentFn originalPresent = nullptr;

        void STDMETHODCALLTYPE SetTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d)
        {
            if (c == immediate) {
                ForgetResources();
            }
            originalSetTargets(c, n, r, d);
        }

        void STDMETHODCALLTYPE SetTargetsUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d,
            UINT us, UINT un, ID3D11UnorderedAccessView* const* u, const UINT* counts)
        {
            if (c == immediate) {
                ForgetResources();
            }
            originalSetTargetsUav(c, n, r, d, us, un, u, counts);
        }

        void STDMETHODCALLTYPE CsUav(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11UnorderedAccessView* const* u, const UINT* counts)
        {
            if (c == immediate) {
                ForgetResources();
            }
            originalCsUav(c, s, n, u, counts);
        }

        void STDMETHODCALLTYPE So(ID3D11DeviceContext* c, UINT n, ID3D11Buffer* const* b, const UINT* o)
        {
            if (c == immediate) {
                VsCb::Forget();
                PsCb::Forget();
                vb::Forget();
                ib::known = false;
                ForgetResources();
            }
            originalSo(c, n, b, o);
        }

        void STDMETHODCALLTYPE Clear(ID3D11DeviceContext* c)
        {
            if (c == immediate) {
                ForgetAll();
            }
            originalClear(c);
        }

        void STDMETHODCALLTYPE Execute(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
        {
            originalExecute(c, list, restore);
            if (c == immediate) {
                ForgetAll();
            }
        }

        void STDMETHODCALLTYPE VsCb1(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k)
        {
            if (c == immediate) {
                VsCb::Forget();
            }
            originalVsCb1(c, s, n, b, f, k);
        }

        void STDMETHODCALLTYPE PsCb1(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k)
        {
            if (c == immediate) {
                PsCb::Forget();
            }
            originalPsCb1(c, s, n, b, f, k);
        }

        void STDMETHODCALLTYPE Swap(ID3D11DeviceContext* c, ID3DDeviceContextState* state, ID3DDeviceContextState** previous)
        {
            originalSwap(c, state, previous);
            if (c == immediate) {
                ForgetAll();
            }
        }

        template <class T, std::size_t N>
        void Compare(T* const (&cache)[N], T** live)
        {
            for (std::size_t i = 0; i < N; ++i) {
                if (cache[i] != Unknown<T>() && cache[i] != live[i]) {
                    ++mismatched;
                }
                if (live[i]) {
                    live[i]->Release();
                }
            }
        }

        template <class T>
        void CompareOne(T* cache, T* live)
        {
            if (cache != Unknown<T>() && cache != live) {
                ++mismatched;
            }
            if (live) {
                live->Release();
            }
        }

        void Check(ID3D11DeviceContext* c)
        {
            ++checked;
            const auto before = mismatched;
            {
                ID3D11ShaderResourceView* live[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, live);
                Compare(PsSrv::cache, live);
                ID3D11ShaderResourceView* vlive[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
                c->VSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, vlive);
                Compare(VsSrv::cache, vlive);
            }
            {
                ID3D11Buffer* live[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
                c->PSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, live);
                Compare(PsCb::cache, live);
                ID3D11Buffer* vlive[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT]{};
                c->VSGetConstantBuffers(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, vlive);
                Compare(VsCb::cache, vlive);
            }
            {
                ID3D11SamplerState* live[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT]{};
                c->PSGetSamplers(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, live);
                Compare(PsSampler::cache, live);
                ID3D11SamplerState* vlive[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT]{};
                c->VSGetSamplers(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT, vlive);
                Compare(VsSampler::cache, vlive);
            }
            {
                ID3D11PixelShader* ps = nullptr;
                UINT n = 0;
                c->PSGetShader(&ps, nullptr, &n);
                CompareOne(PsShader::cache, ps);
                ID3D11VertexShader* vs = nullptr;
                n = 0;
                c->VSGetShader(&vs, nullptr, &n);
                CompareOne(VsShader::cache, vs);
                ID3D11InputLayout* layout = nullptr;
                c->IAGetInputLayout(&layout);
                CompareOne(Layout::cache, layout);
                ID3D11RasterizerState* raster = nullptr;
                c->RSGetState(&raster);
                CompareOne(Raster::cache, raster);
            }
            {
                D3D11_PRIMITIVE_TOPOLOGY t{};
                c->IAGetPrimitiveTopology(&t);
                if (topology::cache != -1 && topology::cache != static_cast<int>(t)) {
                    ++mismatched;
                }
                ID3D11Buffer* b = nullptr;
                DXGI_FORMAT f{};
                UINT o = 0;
                c->IAGetIndexBuffer(&b, &f, &o);
                if (ib::known && (b != ib::buffer || f != ib::format || o != ib::offset)) {
                    ++mismatched;
                }
                if (b) {
                    b->Release();
                }
                ID3D11Buffer* bs[vb::N]{};
                UINT ss[vb::N]{};
                UINT os[vb::N]{};
                c->IAGetVertexBuffers(0, vb::N, bs, ss, os);
                for (std::size_t i = 0; i < vb::N; ++i) {
                    if (vb::buffers[i] != Unknown<ID3D11Buffer>() &&
                        (vb::buffers[i] != bs[i] || (bs[i] && (vb::strides[i] != ss[i] || vb::offsets[i] != os[i])))) {
                        ++mismatched;
                    }
                    if (bs[i]) {
                        bs[i]->Release();
                    }
                }
            }
            {
                ID3D11BlendState* b = nullptr;
                FLOAT f[4]{};
                UINT m = 0;
                c->OMGetBlendState(&b, f, &m);
                if (blend::known && (b != blend::state || m != blend::mask || std::memcmp(f, blend::factor, sizeof(f)) != 0)) {
                    ++mismatched;
                }
                if (b) {
                    b->Release();
                }
                ID3D11DepthStencilState* d = nullptr;
                UINT r = 0;
                c->OMGetDepthStencilState(&d, &r);
                if (depth::known && (d != depth::state || r != depth::ref)) {
                    ++mismatched;
                }
                if (d) {
                    d->Release();
                }
            }
            if (mismatched != before) {
                static bool told = false;
                if (!told) {
                    told = true;
                    Log("state filter: the live state differs from the shadow copy at a draw; the copy is reset");
                }
                ForgetAll();
            }
        }

        void Dropped(ID3D11DeviceContext* context)
        {
            if (settings.verifyState && ++draws % settings.verifyState == 0) {
                Check(context);
            }
        }

        HRESULT STDMETHODCALLTYPE Present(IDXGISwapChain* chain, UINT interval, UINT flags)
        {
            if (++frames % 3600 == 0) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                std::string line;
                std::uint64_t all = 0;
                std::uint64_t dup = 0;
                for (unsigned k = 0; k < kKinds; ++k) {
                    all += calls[k];
                    dup += same[k];
                    line += std::format(", {} {:.0f}/{:.0f}", names[k], calls[k] / 3600.0, same[k] / 3600.0);
                    calls[k] = 0;
                    same[k] = 0;
                }
                Log("state filter: [{:02}:{:02}:{:02}] per frame {:.0f} binds, {:.0f} already in place ({}){}; {} checks, {} mismatched, "
                    "{} resets{}",
                    t.wHour, t.wMinute, t.wSecond, all / 3600.0, dup / 3600.0, filtering ? "dropped" : "counted", line, checked,
                    mismatched, invalidations, draws ? std::format(", {} drops", draws) : "");
            }
            return originalPresent(chain, interval, flags);
        }

        std::string Where(void* function)
        {
            HMODULE module = nullptr;
            wchar_t path[MAX_PATH]{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(function), &module) ||
                !GetModuleFileNameW(module, path, MAX_PATH)) {
                return std::format("{}", function);
            }
            const auto name = std::filesystem::path(path).filename().string();
            return std::format("{}+0x{:x}", name, reinterpret_cast<std::uintptr_t>(function) - reinterpret_cast<std::uintptr_t>(module));
        }

        template <class F>
        bool Hook(void** vtable, std::size_t slot, F hook, F& original)
        {
            return staging::Patch(vtable, slot, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(&original));
        }

        void Install(void** vtable)
        {
            const auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            auto* chain = renderer ? reinterpret_cast<IDXGISwapChain*>(renderer->GetRuntimeData().renderWindows[0].swapChain) : nullptr;
            immediate = renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
            if (!immediate || !chain) {
                Log("state filter: no context or swap chain");
                return;
            }
            // Where each context entry points before this plugin touches it, so profile offsets in the
            // runtime can be named by API call.
            std::string entries;
            for (std::size_t slot = 7; slot <= 58; ++slot) {
                entries += std::format(" {}={}", slot, Where(vtable[slot]));
            }
            Log("state filter: context entries{}", entries);
            ID3D11DeviceContext1* context1 = nullptr;
            const bool has1 = SUCCEEDED(immediate->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1)));
            if (context1) {
                context1->Release();
            }
            ForgetAll();
            invalidations = 0;
            // The forgetting hooks go in before any bind is filtered, so no unbinding path is missed.
            bool ok = Hook(vtable, 33, &SetTargets, originalSetTargets) && Hook(vtable, 34, &SetTargetsUav, originalSetTargetsUav) &&
                      Hook(vtable, 68, &CsUav, originalCsUav) && Hook(vtable, 37, &So, originalSo) &&
                      Hook(vtable, 110, &Clear, originalClear) && Hook(vtable, 58, &Execute, originalExecute);
            if (ok && has1) {
                ok = Hook(vtable, 119, &VsCb1, originalVsCb1) && Hook(vtable, 123, &PsCb1, originalPsCb1) &&
                     Hook(vtable, 131, &Swap, originalSwap);
            }
            ok = ok && Hook(*reinterpret_cast<void***>(chain), 8, &Present, originalPresent);
            // Mode 3 filters only constant-buffer binds, which are nearly all repeats, and leaves the rest of the
            // context untouched so the other binds pay no hook cost.
            if (settings.stateFilter == 3) {
                ok = ok && Hook(vtable, 7, &VsCb::Hook, VsCb::original) && Hook(vtable, 16, &PsCb::Hook, PsCb::original);
                if (!ok) {
                    Log("state filter: vtable patch failed, filter stays off");
                    return;
                }
                filtering = has1;
                Log("state filter: installed for constant buffers only, {}, verify every {} drops",
                    filtering ? "dropping repeated binds" : "counting only", settings.verifyState);
                return;
            }
            ok = ok && Hook(vtable, 7, &VsCb::Hook, VsCb::original) && Hook(vtable, 8, &PsSrv::Hook, PsSrv::original) &&
                 Hook(vtable, 9, &PsShader::Hook, PsShader::original) && Hook(vtable, 10, &PsSampler::Hook, PsSampler::original) &&
                 Hook(vtable, 11, &VsShader::Hook, VsShader::original) && Hook(vtable, 16, &PsCb::Hook, PsCb::original) &&
                 Hook(vtable, 17, &Layout::Hook, Layout::original) && Hook(vtable, 18, &vb::Hook, vb::original) &&
                 Hook(vtable, 19, &ib::Hook, ib::original) && Hook(vtable, 24, &topology::Hook, topology::original) &&
                 Hook(vtable, 25, &VsSrv::Hook, VsSrv::original) && Hook(vtable, 26, &VsSampler::Hook, VsSampler::original) &&
                 Hook(vtable, 35, &blend::Hook, blend::original) && Hook(vtable, 36, &depth::Hook, depth::original) &&
                 Hook(vtable, 43, &Raster::Hook, Raster::original);
            if (!ok) {
                Log("state filter: vtable patch failed, filter stays off");
                return;
            }
            filtering = has1 && settings.stateFilter >= 2;
            Log("state filter: installed, {}{}, verify every {} drops", filtering ? "dropping repeated binds" : "counting only",
                has1 ? "" : " (no ID3D11DeviceContext1, so only counting)", settings.verifyState);
        }
    }

    // BSOcclusionPlane rebuilds its five frustum planes from its corners and the eye position every
    // time an object is tested against it, so with a few occluders and thousands of tested objects
    // the same planes are recomputed thousands of times per frame with identical inputs. The build is
    // a pure function of the corners, the four edge-enable bytes after them and the eye position, so
    // this memo keys on exactly those bytes and replays the stored outputs bit for bit on a match.
    // A miss runs the original. The corner refresh runs first either way because the corners are
    // derived lazily from the plane's transform behind a dirty flag.
    namespace occlusion
    {
        using BuildFn = void (*)(std::byte*, const float*);
        using RefreshFn = void (*)(std::byte*);

        constexpr std::size_t keyBegin = 0xC0;
        constexpr std::size_t keyEnd = 0xF4;
        constexpr std::size_t firstPlane = 0x50;
        constexpr std::size_t firstPlaneEnd = 0x60;
        constexpr std::size_t otherPlanes = 0x70;
        constexpr std::size_t otherPlanesEnd = 0xB4;
        constexpr std::size_t slots = 256;
        constexpr std::size_t objectSize = 0x118;

        struct Entry
        {
            bool valid = false;
            std::byte key[keyEnd - keyBegin + 12];
            std::byte first[firstPlaneEnd - firstPlane];
            std::byte others[otherPlanesEnd - otherPlanes];
        };

        BuildFn original = nullptr;
        RefreshFn refresh = nullptr;
        std::atomic<std::uint64_t> hits{ 0 };
        std::atomic<std::uint64_t> misses{ 0 };
        std::atomic<std::uint64_t> verified{ 0 };
        std::atomic<std::uint64_t> mismatches{ 0 };

        // Rebuilds the planes the slow way on a private copy of the object and compares every output byte
        // with what the memo replayed. The copy keeps the live object untouched, so verification never
        // changes what the game sees.
        void Verify(const std::byte* plane, const float* eye)
        {
            alignas(16) std::byte copy[objectSize];
            std::memcpy(copy, plane, objectSize);
            original(copy, eye);
            const bool same = std::memcmp(copy + firstPlane, plane + firstPlane, firstPlaneEnd - firstPlane) == 0 &&
                              std::memcmp(copy + otherPlanes, plane + otherPlanes, otherPlanesEnd - otherPlanes) == 0;
            const auto n = verified.fetch_add(1) + 1;
            if (!same) {
                std::size_t at = 0;
                while (at < objectSize && copy[at] == plane[at]) {
                    ++at;
                }
                if (mismatches.fetch_add(1) < 8) {
                    Log("occlusion planes: replay {} differs from a rebuild, first differing offset {:#x}", n, at);
                }
            }
            // Local time on each progress line lets a run match the samples to its scenes.
            if (n % 5000 == 0) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                Log("occlusion planes: [{:02}:{:02}:{:02}] verified {} replays against a rebuild, {} differed", t.wHour,
                    t.wMinute, t.wSecond, n, mismatches.load());
            }
        }

        // Two ways per set: culling alternates between a few eye positions per object (shadow and main
        // passes), so a single slot evicts the entry the next call would have hit.
        struct Set
        {
            Entry way[2];
            std::uint8_t recent = 0;
        };

        // Per thread, so concurrent culling jobs never read an entry another thread is writing.
        thread_local Set* table = nullptr;
        thread_local std::uint32_t localHits = 0;
        thread_local std::uint32_t localMisses = 0;
        thread_local std::uint32_t localSample = 0;

        void Flush()
        {
            const auto total = hits.fetch_add(localHits) + localHits + misses.fetch_add(localMisses) + localMisses;
            localHits = 0;
            localMisses = 0;
            static std::atomic<std::uint64_t> nextReport{ 100'000 };
            auto due = nextReport.load();
            if (total >= due && nextReport.compare_exchange_strong(due, due * 4)) {
                Log("occlusion planes: {} hits, {} misses", hits.load(), misses.load());
            }
        }

        void Hooked(std::byte* plane, const float* eye)
        {
            if (!table) {
                table = new (std::nothrow) Set[slots]{};
                if (!table) {
                    original(plane, eye);
                    return;
                }
            }
            refresh(plane);
            std::byte key[sizeof(Entry::key)];
            std::memcpy(key, plane + keyBegin, keyEnd - keyBegin);
            std::memcpy(key + (keyEnd - keyBegin), eye, 12);
            auto& set = table[(reinterpret_cast<std::uintptr_t>(plane) >> 4) % slots];
            Entry* hit = nullptr;
            for (std::uint8_t i = 0; i < 2; ++i) {
                if (set.way[i].valid && std::memcmp(set.way[i].key, key, sizeof(key)) == 0) {
                    hit = &set.way[i];
                    set.recent = i;
                    break;
                }
            }
            if (hit) {
                std::memcpy(plane + firstPlane, hit->first, sizeof(hit->first));
                std::memcpy(plane + otherPlanes, hit->others, sizeof(hit->others));
                ++localHits;
                // Sampling every Nth hit spreads the check over the whole session instead of its first scene.
                if (settings.verifyOcclusion && ++localSample >= settings.verifyOcclusion) {
                    localSample = 0;
                    Verify(plane, eye);
                }
            } else {
                original(plane, eye);
                set.recent ^= 1;
                auto& entry = set.way[set.recent];
                std::memcpy(entry.key, key, sizeof(key));
                std::memcpy(entry.first, plane + firstPlane, sizeof(entry.first));
                std::memcpy(entry.others, plane + otherPlanes, sizeof(entry.others));
                entry.valid = true;
                ++localMisses;
            }
            if (localHits + localMisses >= 65536) {
                Flush();
            }
        }

        void Install()
        {
            const REL::Relocation<std::uintptr_t> build{ REL::ID(76429) };
            const REL::Relocation<std::uintptr_t> corners{ REL::ID(76426) };
            if (const auto owner = JumpOwner(build.address()); !owner.empty()) {
                Log("occlusion planes: skipped, the occlusion plane frustum build is already hooked by {}", owner);
                return;
            }
            refresh = reinterpret_cast<RefreshFn>(corners.address());
            auto* address = reinterpret_cast<void*>(build.address());
            if (MH_CreateHook(address, reinterpret_cast<void*>(&Hooked), reinterpret_cast<void**>(&original)) != MH_OK ||
                MH_EnableHook(address) != MH_OK) {
                Log("occlusion planes: hook failed");
                return;
            }
            Log("occlusion planes: installed");
        }
    }

    // Community Shaders' skylighting pass builds a BSFixedString from the literal "BSX" for every object it
    // draws, and each build is a locked string-pool lookup. The pool always hands back the same entry for the
    // same text, so once that entry is known the build is replaced by taking one more reference to it.
    namespace bsx
    {
        using CtorFn = RE::BSFixedString* (*)(RE::BSFixedString*, const char*);

        CtorFn original = nullptr;
        HMODULE shaders = nullptr;
        std::atomic<const char*> literal{ nullptr };
        // A reference this plugin never releases, so the cached entry outlives every copy handed out.
        const char* held = nullptr;
        std::atomic_flag learning = ATOMIC_FLAG_INIT;
        std::atomic<std::uint64_t> cached{ 0 };
        std::atomic<std::uint64_t> passed{ 0 };
        thread_local std::uint32_t localCached = 0;
        thread_local std::uint32_t localPassed = 0;

        void Flush()
        {
            const auto c = cached.fetch_add(localCached) + localCached;
            const auto p = passed.fetch_add(localPassed) + localPassed;
            localCached = 0;
            localPassed = 0;
            static std::atomic<std::uint64_t> nextReport{ 1'000'000 };
            auto due = nextReport.load();
            if (c + p >= due && nextReport.compare_exchange_strong(due, due * 4)) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                Log("bsx key: [{:02}:{:02}:{:02}] {} string builds served from the cached entry, {} passed through",
                    t.wHour, t.wMinute, t.wSecond, c, p);
            }
        }

        void Learn(const char* text, const char* entry)
        {
            if (learning.test_and_set()) {
                return;
            }
            const char* mine = nullptr;
            original(reinterpret_cast<RE::BSFixedString*>(&mine), text);
            if (!mine || mine != entry) {
                Log("bsx key: the pool returned a different entry for the same text; cache left off");
                return;
            }
            held = mine;
            literal.store(text, std::memory_order_release);
            Log("bsx key: learned the Community Shaders literal");
        }

        RE::BSFixedString* Hooked(RE::BSFixedString* self, const char* text)
        {
            if (text && text == literal.load(std::memory_order_acquire)) {
                (reinterpret_cast<RE::BSStringPool::Entry*>(const_cast<char*>(held)) - 1)->acquire();
                *reinterpret_cast<const char**>(self) = held;
                if (++localCached >= 65536) {
                    Flush();
                }
                return self;
            }
            auto* result = original(self, text);
            if (++localPassed >= 65536) {
                Flush();
            }
            if (!literal.load(std::memory_order_relaxed) && text && text[0] == 'B' && std::strcmp(text, "BSX") == 0) {
                HMODULE from = nullptr;
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(_ReturnAddress()), &from) &&
                    from == shaders) {
                    Learn(text, *reinterpret_cast<const char* const*>(self));
                }
            }
            return result;
        }

        void Install()
        {
            shaders = GetModuleHandleW(L"CommunityShaders.dll");
            if (!shaders) {
                Log("bsx key: skipped, CommunityShaders.dll is not loaded");
                return;
            }
            const REL::Relocation<std::uintptr_t> ctor{ REL::ID(69161) };
            if (const auto owner = JumpOwner(ctor.address()); !owner.empty()) {
                Log("bsx key: skipped, the BSFixedString constructor is already hooked by {}", owner);
                return;
            }
            auto* address = reinterpret_cast<void*>(ctor.address());
            if (MH_CreateHook(address, reinterpret_cast<void*>(&Hooked), reinterpret_cast<void**>(&original)) != MH_OK ||
                MH_EnableHook(address) != MH_OK) {
                Log("bsx key: hook failed");
                return;
            }
            Log("bsx key: installed");
        }
    }

    // The water system refreshes the cube map around the player two faces a frame, about 0.7 ms of GPU time,
    // whether or not any water is on screen. Its only reader is the water shader, so on frames where the water
    // system itself found no water object visible the refresh has no consumer. Mode 1 only counts such frames;
    // mode 2 skips their refresh the way the engine's own refresh-interval check does.
    namespace reflections
    {
        using UpdateFn = std::uint64_t (*)(std::uintptr_t);

        UpdateFn original = nullptr;
        std::uint64_t calls = 0;
        std::uint64_t unseen = 0;
        std::uint64_t nextReport = 3600;

        bool AnyWaterVisible()
        {
            static const REL::Relocation<std::uintptr_t*> system{ REL::ID(400450) };
            const auto water = *system;
            if (!water) {
                return true;
            }
            const auto objects = *reinterpret_cast<std::uintptr_t**>(water + 0x20);
            const auto count = *reinterpret_cast<std::uint32_t*>(water + 0x30);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (objects[i] && (*reinterpret_cast<std::uint8_t*>(objects[i] + 0x70) & 1) != 0) {
                    return true;
                }
            }
            return false;
        }

        std::uint64_t Hooked(std::uintptr_t self)
        {
            ++calls;
            const bool idle = !AnyWaterVisible();
            unseen += idle;
            if (calls >= nextReport) {
                nextReport += 3600;
                SYSTEMTIME t;
                GetLocalTime(&t);
                Log("reflections: [{:02}:{:02}:{:02}] {} updates, {} with no water visible{}", t.wHour, t.wMinute, t.wSecond,
                    calls, unseen, settings.reflectionGate >= 2 ? " (skipped)" : "");
            }
            if (idle && settings.reflectionGate >= 2) {
                *reinterpret_cast<std::uint8_t*>(self + 0x80) = 0;
                return 0;
            }
            return original(self);
        }

        void Install()
        {
            const REL::Relocation<std::uintptr_t> update{ REL::ID(32160) };
            if (const auto owner = JumpOwner(update.address()); !owner.empty()) {
                Log("reflections: skipped, the reflection update is already hooked by {}", owner);
                return;
            }
            auto* address = reinterpret_cast<void*>(update.address());
            if (MH_CreateHook(address, reinterpret_cast<void*>(&Hooked), reinterpret_cast<void**>(&original)) != MH_OK ||
                MH_EnableHook(address) != MH_OK) {
                Log("reflections: hook failed");
                return;
            }
            Log("reflections: installed, mode {}", settings.reflectionGate);
        }
    }

    void OnMessage(SKSE::MessagingInterface::Message* message)
    {
        if (message->type == SKSE::MessagingInterface::kPostPostLoad && settings.alphaTest) {
            alpha::Install();
        }
        if (message->type == SKSE::MessagingInterface::kPostPostLoad && settings.bsxKey) {
            bsx::Install();
        }
        if (message->type == SKSE::MessagingInterface::kPostPostLoad && settings.reflectionGate) {
            reflections::Install();
        }
        if (message->type == SKSE::MessagingInterface::kPostPostLoad && settings.occlusionPlanes) {
            occlusion::Install();
        } else if (message->type == SKSE::MessagingInterface::kDataLoaded && settings.perFrameStaging) {
            staging::Install();
        }
    }
}

SKSE_PLUGIN_VERSION = [] {
    SKSE::PluginVersionData version{};
    version.PluginVersion(REL::Version{ 0, 1, 0, 0 });
    version.PluginName("PerfFixes");
    version.UsesAddressLibrary();
    version.UsesUpdatedStructs();
    return version;
}();

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse, SKSE::InitInfo{ .log = false });
    OpenLog();
    settings = ReadSettings();
    Log("PerfFixes 0.1.0: alpha test {}, per-frame staging {}, dedup {}, buffer dedup {}, occlusion plane memo {}, cached BSX key {}, probe {} maps",
        settings.alphaTest ? "on" : "off", settings.perFrameStaging ? "on" : "off", settings.perFrameDedup ? "on" : "off",
        settings.bufferDedup ? "on" : "off", settings.occlusionPlanes ? "on" : "off", settings.bsxKey ? "on" : "off", settings.probeMaps);
    const auto hooks = MH_Initialize();
    if (hooks != MH_OK && hooks != MH_ERROR_ALREADY_INITIALIZED) {
        Log("MinHook init failed");
        return false;
    }
    const auto messages = SKSE::GetMessagingInterface();
    return messages && messages->RegisterListener(OnMessage);
}
