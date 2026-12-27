// UUEPBS - one-shot GPU readback of mesh buffers (see gpu_readback.hpp)
#include "gpu_readback.hpp"

#include "pose_hook.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <string>

namespace uuepbs::gpu
{
    namespace
    {
        bool plausible_ptr(uintptr_t p) { return p >= 0x10000 && p < 0x00007FFFFFFFFFFFull && (p & 7) == 0; }

        // Base name (lower case) of the module that holds `address`, "" when none.
        std::wstring module_of(uintptr_t address)
        {
            HMODULE mod = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &mod) ||
                !mod)
            {
                return {};
            }
            wchar_t path[MAX_PATH]{};
            GetModuleFileNameW(mod, path, MAX_PATH);
            std::wstring name(path);
            const size_t slash = name.find_last_of(L"\\/");
            if (slash != std::wstring::npos)
            {
                name = name.substr(slash + 1);
            }
            for (wchar_t& c : name)
            {
                c = static_cast<wchar_t>(std::towlower(c));
            }
            return name;
        }

        // A COM object of the Direct3D runtime: its vtable and its QueryInterface both live in one of these.
        int d3d_object(uintptr_t obj)
        {
            uintptr_t vt = 0, qi = 0;
            if (!plausible_ptr(obj) || !hook::safe_read(obj, &vt, sizeof(vt)) || !plausible_ptr(vt) || !hook::safe_read(vt, &qi, sizeof(qi)))
            {
                return 0;
            }
            const std::wstring a = module_of(vt);
            if (a.empty() || a != module_of(qi))
            {
                return 0;
            }
            if (a == L"d3d11.dll" || a == L"d3d11sdklayers.dll" || a == L"d3d11_3sdklayers.dll")
            {
                return 11;
            }
            if (a == L"d3d12.dll" || a == L"d3d12core.dll" || a == L"d3d12sdklayers.dll")
            {
                return 12;
            }
            return 0;
        }

        // QueryInterface on an object that is known to be a Direct3D one; still guarded.
        bool guarded_qi(void* obj, const IID& iid, void** out)
        {
            __try
            {
                return SUCCEEDED(static_cast<IUnknown*>(obj)->QueryInterface(iid, out)) && *out;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                *out = nullptr;
                return false;
            }
        }

        template <typename T>
        void release(T*& p)
        {
            if (p)
            {
                p->Release();
                p = nullptr;
            }
        }

        // The ID3D12Resource / ID3D11Buffer (AddRef'd) among the pointers of the first `bytes` of `obj`.
        void* find_resource(uintptr_t obj, size_t bytes, int& api)
        {
            uintptr_t words[0x200 / 8]{};
            const size_t n = std::min(bytes / 8, std::size(words));
            if (!hook::safe_read(obj, words, n * 8))
            {
                return nullptr;
            }
            for (size_t i = 0; i < n; ++i)
            {
                const int kind = d3d_object(words[i]);
                if (kind == 11)
                {
                    void* b = nullptr;
                    if (guarded_qi(reinterpret_cast<void*>(words[i]), __uuidof(ID3D11Buffer), &b))
                    {
                        api = 11;
                        return b;
                    }
                }
                else if (kind == 12)
                {
                    void* r = nullptr;
                    if (guarded_qi(reinterpret_cast<void*>(words[i]), __uuidof(ID3D12Resource), &r))
                    {
                        if (static_cast<ID3D12Resource*>(r)->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                        {
                            api = 12;
                            return r;
                        }
                        static_cast<ID3D12Resource*>(r)->Release();
                    }
                }
            }
            return nullptr;
        }

        // A GPU virtual address inside [base, base + width - size] among the first `bytes` of `obj`.
        bool find_address(uintptr_t obj, size_t bytes, uint64_t base, uint64_t width, uint32_t size, uint64_t& offset)
        {
            uint64_t words[0x200 / 8]{};
            const size_t n = std::min(bytes / 8, std::size(words));
            if (!hook::safe_read(obj, words, n * 8))
            {
                return false;
            }
            for (size_t i = 0; i < n; ++i)
            {
                if (words[i] >= base && words[i] < base + width && words[i] - base + size <= width)
                {
                    offset = words[i] - base;
                    return true;
                }
            }
            return false;
        }
    } // namespace

    std::string loaded_apis()
    {
        const bool d11 = GetModuleHandleW(L"d3d11.dll") != nullptr, d12 = GetModuleHandleW(L"d3d12.dll") != nullptr;
        return d11 && d12 ? "D3D11 + D3D12" : d12 ? "D3D12" : d11 ? "D3D11" : "none";
    }

    Readback::Readback() = default;

    Readback::~Readback()
    {
        release_writer();
        for (auto& [key, n] : m_cache)
        {
            (void)key;
            if (n.resource)
            {
                static_cast<IUnknown*>(n.resource)->Release();
            }
        }
    }

    std::string Readback::api() const
    {
        return m_api == 12 ? "D3D12" : m_api == 11 ? "D3D11" : "Direct3D (" + loaded_apis() + " loaded)";
    }

    Readback::Native Readback::resolve_now(uintptr_t rhi, uint32_t size)
    {
        Native n;
        int api = 0;
        void* res = find_resource(rhi, 0x200, api);
        uintptr_t holder = rhi;
        if (!res)
        {
            // D3D12: FD3D12Buffer -> FD3D12ResourceLocation::UnderlyingResource (FD3D12Resource) -> ID3D12Resource
            uintptr_t words[0x200 / 8]{};
            if (hook::safe_read(rhi, words, sizeof(words)))
            {
                for (size_t i = 1; i < std::size(words) && !res; ++i)
                {
                    if (plausible_ptr(words[i]) && !d3d_object(words[i]))
                    {
                        res = find_resource(words[i], 0x100, api);
                        holder = words[i];
                    }
                }
            }
        }
        if (res && api == 11)
        {
            D3D11_BUFFER_DESC d{};
            static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
            n = {11, res, 0, d.ByteWidth};
        }
        else if (res && api == 12)
        {
            auto* r = static_cast<ID3D12Resource*>(res);
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            const uint64_t base = r->GetGPUVirtualAddress();
            uint64_t offset = 0;
            // the location keeps the buffer's own GPU address next to the resource pointer
            if (find_address(rhi, 0x200, base, d.Width, size, offset) || (holder != rhi && find_address(holder, 0x100, base, d.Width, size, offset)) ||
                d.Width == size)
            {
                n = {12, res, offset, d.Width - offset};
            }
            else
            {
                r->Release();
            }
        }
        (void)holder;
        return n;
    }

    const Readback::Native& Readback::resolve(uintptr_t rhi, uint32_t size)
    {
        const auto it = m_cache.find({rhi, size});
        if (it != m_cache.end())
        {
            return it->second;
        }
        const Native n = resolve_now(rhi, size);
        if (n.api)
        {
            m_api = n.api;
        }
        return m_cache.emplace(std::make_pair(rhi, size), n).first->second;
    }

    bool Readback::still_same(uintptr_t rhi, uint32_t size)
    {
        const Native& known = resolve(rhi, size);
        Native now = resolve_now(rhi, size);
        const bool same = known.api && now.api == known.api && now.resource == known.resource && now.offset == known.offset;
        if (now.resource)
        {
            static_cast<IUnknown*>(now.resource)->Release();
        }
        return same;
    }

    bool Readback::holds(uintptr_t rhi, uint32_t size)
    {
        const Native& n = resolve(rhi, size);
        return n.api != 0 && n.capacity >= size;
    }

    bool Readback::fetch(uintptr_t rhi, uint32_t size, std::vector<uint8_t>& out, std::string& why)
    {
        const Native& n = resolve(rhi, size);
        if (!n.api || n.capacity < size)
        {
            why = "not a GPU buffer of that size";
            return false;
        }
        return n.api == 12 ? fetch12(n, size, out, why) : fetch11(n, size, out, why);
    }

    bool Readback::fetch12(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why)
    {
        auto* src = static_cast<ID3D12Resource*>(n.resource);
        ID3D12Device* dev = nullptr;
        ID3D12Resource* staging = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE done = nullptr;
        bool resident = false, ok = false;
        do
        {
            if (FAILED(src->GetDevice(IID_PPV_ARGS(&dev))))
            {
                why = "no device";
                break;
            }
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = size;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&staging))))
            {
                why = "could not create the readback buffer";
                break;
            }
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; // static buffers sit in read states a copy queue may not use
            if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
                FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
                FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
                FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            {
                why = "could not create a command queue";
                break;
            }
            // Keep the source resident for the copy (reference counted: balanced by Evict below). Placed
            // resources refuse this; their heap is resident while the game draws the mesh.
            ID3D12Pageable* page = src;
            resident = SUCCEEDED(dev->MakeResident(1, &page));
            list->CopyBufferRegion(staging, 0, src, n.offset, size);
            if (FAILED(list->Close()))
            {
                why = "copy refused";
                break;
            }
            ID3D12CommandList* lists[] = {list};
            queue->ExecuteCommandLists(1, lists);
            done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!done || FAILED(queue->Signal(fence, 1)) || FAILED(fence->SetEventOnCompletion(1, done)) || WaitForSingleObject(done, 5000) != WAIT_OBJECT_0)
            {
                why = "the GPU copy did not finish";
                break;
            }
            if (dev->GetDeviceRemovedReason() != S_OK)
            {
                why = "device lost";
                break;
            }
            void* mapped = nullptr;
            const D3D12_RANGE range{0, size};
            if (FAILED(staging->Map(0, &range, &mapped)) || !mapped)
            {
                why = "could not map the readback buffer";
                break;
            }
            out.resize(size);
            std::memcpy(out.data(), mapped, size);
            const D3D12_RANGE none{0, 0};
            staging->Unmap(0, &none);
            ok = true;
        } while (false);
        if (resident)
        {
            ID3D12Pageable* page = src;
            dev->Evict(1, &page);
        }
        if (done)
        {
            CloseHandle(done);
        }
        release(fence);
        release(list);
        release(alloc);
        release(queue);
        release(staging);
        release(dev);
        return ok;
    }

    bool Readback::fetch11(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why)
    {
        auto* src = static_cast<ID3D11Buffer*>(n.resource);
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Multithread* mt = nullptr;
        ID3D11Buffer* staging = nullptr;
        bool ok = false;
        do
        {
            src->GetDevice(&dev);
            if (!dev)
            {
                why = "no device";
                break;
            }
            dev->GetImmediateContext(&ctx);
            if (!ctx || FAILED(ctx->QueryInterface(IID_PPV_ARGS(&mt))))
            {
                why = "no ID3D11Multithread (needs Windows 10): the immediate context cannot be shared safely";
                break;
            }
            D3D11_BUFFER_DESC d{};
            d.ByteWidth = size;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateBuffer(&d, nullptr, &staging)))
            {
                why = "could not create the staging buffer";
                break;
            }
            if (!mt->GetMultithreadProtected())
            {
                // The game's render thread owns the immediate context. With protection on, each of its calls
                // takes the context lock; give calls already under way a moment to finish before we take it.
                mt->SetMultithreadProtected(TRUE);
                m_notes += "D3D11 multithread protection switched on for the readback (stays on)\n";
                Sleep(100);
            }
            mt->Enter();
            const D3D11_BOX box{0, 0, 0, size, 1, 1};
            ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, src, 0, &box);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)) && m.pData)
            {
                out.resize(size);
                std::memcpy(out.data(), m.pData, size);
                ctx->Unmap(staging, 0);
                ok = true;
            }
            else
            {
                why = "could not map the staging buffer";
            }
            mt->Leave();
        } while (false);
        release(staging);
        release(mt);
        release(ctx);
        release(dev);
        return ok;
    }

    // ---- writing (Real-time 3D Model Sculptor) ------------------------------------------------------

    void Readback::release_writer()
    {
        for (void** p : {&m_w12.upload, &m_w12.fence, &m_w12.list, &m_w12.allocator, &m_w12.queue, &m_w12.device})
        {
            if (*p)
            {
                static_cast<IUnknown*>(*p)->Release();
                *p = nullptr;
            }
        }
        if (m_w12.event)
        {
            CloseHandle(static_cast<HANDLE>(m_w12.event));
            m_w12.event = nullptr;
        }
        m_w12.upload_size = 0;
    }

    bool Readback::write(uintptr_t rhi, uint32_t size, uint32_t offset, const void* data, uint32_t bytes, std::string& why)
    {
        return write(rhi, size, std::vector<Piece>{{offset, bytes, data}}, why);
    }

    bool Readback::write(uintptr_t rhi, uint32_t size, const std::vector<Piece>& pieces, std::string& why)
    {
        const Native& n = resolve(rhi, size);
        if (!n.api || n.capacity < size)
        {
            why = "not a GPU buffer of that size";
            return false;
        }
        std::vector<Piece> todo;
        uint64_t total = 0;
        for (const Piece& p : pieces)
        {
            if (static_cast<uint64_t>(p.offset) + p.bytes > size || (p.bytes && !p.data))
            {
                why = "a piece lies outside the buffer";
                return false;
            }
            if (p.bytes)
            {
                todo.push_back(p);
                total += (p.bytes + 15u) & ~15u; // pieces 16-byte aligned in the upload buffer
            }
        }
        if (todo.empty())
        {
            return true;
        }
        return n.api == 12 ? write12(n, todo, total, why) : write11(n, todo, why);
    }

    bool Readback::write12(const Native& n, const std::vector<Piece>& pieces, uint64_t total, std::string& why)
    {
        auto* dst = static_cast<ID3D12Resource*>(n.resource);
        D3D12_HEAP_PROPERTIES hp{};
        if (SUCCEEDED(dst->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD)
        {
            // a buffer in CPU-visible memory (some engines keep small static buffers there): written directly
            void* mapped = nullptr;
            const D3D12_RANGE none{0, 0};
            if (FAILED(dst->Map(0, &none, &mapped)) || !mapped)
            {
                why = "could not map the buffer";
                return false;
            }
            SIZE_T lo = ~SIZE_T{0}, hi = 0;
            for (const Piece& p : pieces)
            {
                std::memcpy(static_cast<uint8_t*>(mapped) + n.offset + p.offset, p.data, p.bytes);
                lo = std::min<SIZE_T>(lo, static_cast<SIZE_T>(n.offset + p.offset));
                hi = std::max<SIZE_T>(hi, static_cast<SIZE_T>(n.offset + p.offset + p.bytes));
            }
            const D3D12_RANGE wrote{lo, hi};
            dst->Unmap(0, &wrote);
            return true;
        }
        Writer12& w = m_w12;
        ID3D12Device* dev = nullptr;
        if (FAILED(dst->GetDevice(IID_PPV_ARGS(&dev))))
        {
            why = "no device";
            return false;
        }
        if (w.device != dev)
        {
            release_writer(); // another device (the game recreated it): start over
            w.device = dev;
            dev->AddRef();
        }
        dev->Release(); // w.device holds it
        auto* device = static_cast<ID3D12Device*>(w.device);
        if (!w.queue)
        {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ID3D12CommandQueue* q = nullptr;
            ID3D12CommandAllocator* a = nullptr;
            ID3D12GraphicsCommandList* l = nullptr;
            ID3D12Fence* f = nullptr;
            if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) ||
                FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))) ||
                FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&l))) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))))
            {
                release(q);
                release(a);
                release(l);
                release(f);
                why = "could not create a command queue";
                return false;
            }
            l->Close();
            w.queue = q;
            w.allocator = a;
            w.list = l;
            w.fence = f;
            w.value = 0;
            w.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        if (w.upload_size < total)
        {
            if (w.upload)
            {
                static_cast<IUnknown*>(w.upload)->Release();
                w.upload = nullptr;
            }
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = (total + 0xFFFF) & ~0xFFFFull;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ID3D12Resource* up = nullptr;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up))))
            {
                why = "could not create the upload buffer";
                return false;
            }
            w.upload = up;
            w.upload_size = desc.Width;
        }
        auto* upload = static_cast<ID3D12Resource*>(w.upload);
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        if (FAILED(upload->Map(0, &none, &mapped)) || !mapped)
        {
            why = "could not map the upload buffer";
            return false;
        }
        std::vector<uint64_t> at;
        at.reserve(pieces.size());
        uint64_t used = 0;
        for (const Piece& p : pieces)
        {
            at.push_back(used);
            std::memcpy(static_cast<uint8_t*>(mapped) + used, p.data, p.bytes);
            used += (p.bytes + 15u) & ~15u;
        }
        const D3D12_RANGE wrote{0, static_cast<SIZE_T>(used)};
        upload->Unmap(0, &wrote);

        auto* alloc = static_cast<ID3D12CommandAllocator*>(w.allocator);
        auto* list = static_cast<ID3D12GraphicsCommandList*>(w.list);
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr)))
        {
            why = "could not reset the command list";
            return false;
        }
        // Static vertex buffers stay in a read state the engine does not track; held in COPY_DEST for the copy
        // and put back. GENERIC_READ covers every read state, so the caches the game reads through are flushed.
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = dst;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_GENERIC_READ;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1, &b);
        for (size_t i = 0; i < pieces.size(); ++i)
        {
            list->CopyBufferRegion(dst, n.offset + pieces[i].offset, upload, at[i], pieces[i].bytes);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1, &b);
        if (FAILED(list->Close()))
        {
            why = "copy refused";
            return false;
        }
        ID3D12Pageable* page = dst;
        const bool resident = SUCCEEDED(device->MakeResident(1, &page));
        ID3D12CommandList* lists[] = {list};
        auto* queue = static_cast<ID3D12CommandQueue*>(w.queue);
        auto* fence = static_cast<ID3D12Fence*>(w.fence);
        queue->ExecuteCommandLists(1, lists);
        const uint64_t v = ++w.value;
        const bool waited = w.event && SUCCEEDED(queue->Signal(fence, v)) && SUCCEEDED(fence->SetEventOnCompletion(v, static_cast<HANDLE>(w.event))) &&
                            WaitForSingleObject(static_cast<HANDLE>(w.event), 5000) == WAIT_OBJECT_0;
        if (resident)
        {
            device->Evict(1, &page);
        }
        if (!waited)
        {
            why = "the GPU copy did not finish";
            release_writer();
            return false;
        }
        if (device->GetDeviceRemovedReason() != S_OK)
        {
            why = "device lost";
            release_writer();
            return false;
        }
        return true;
    }

    bool Readback::write11(const Native& n, const std::vector<Piece>& pieces, std::string& why)
    {
        auto* dst = static_cast<ID3D11Buffer*>(n.resource);
        D3D11_BUFFER_DESC d{};
        dst->GetDesc(&d);
        if (d.Usage != D3D11_USAGE_DEFAULT)
        {
            why = d.Usage == D3D11_USAGE_IMMUTABLE ? "the game made this buffer immutable (D3D11): it cannot be written"
                                                   : "the buffer is not a default-usage one (D3D11)";
            return false;
        }
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Multithread* mt = nullptr;
        bool ok = false;
        dst->GetDevice(&dev);
        if (dev)
        {
            dev->GetImmediateContext(&ctx);
        }
        if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mt))))
        {
            if (!mt->GetMultithreadProtected())
            {
                mt->SetMultithreadProtected(TRUE);
                Sleep(100);
            }
            mt->Enter();
            for (const Piece& p : pieces)
            {
                const D3D11_BOX box{static_cast<UINT>(n.offset + p.offset), 0, 0, static_cast<UINT>(n.offset + p.offset + p.bytes), 1, 1};
                ctx->UpdateSubresource(dst, 0, &box, p.data, 0, 0);
            }
            mt->Leave();
            ok = true;
        }
        else
        {
            why = "no ID3D11Multithread (needs Windows 10): the immediate context cannot be shared safely";
        }
        release(mt);
        release(ctx);
        release(dev);
        return ok;
    }
} // namespace uuepbs::gpu
