// UUEPBS - copies a mesh buffer back from the game's GPU, once (prototype for the mesh overlay)
//
// Cooked games drop the CPU copy of their skeletal mesh vertices after uploading them, so the only
// complete copy is the GPU's. Given an RHI buffer object (FRHIBuffer / FRHIVertexBuffer), this finds
// the Direct3D resource behind it without engine symbols:
//   * D3D11: an ID3D11Buffer pointer inside the RHI object (FD3D11Buffer::Resource)
//   * D3D12: an ID3D12Resource one pointer further (FD3D12ResourceLocation -> FD3D12Resource), plus
//     the buffer's place inside it (UE pools buffers: the GPU virtual address in the location says where)
// Only objects whose vtable lies in the Direct3D runtime (d3d11.dll, d3d12.dll, D3D12Core.dll) are ever
// called, and only through QueryInterface first.
//
// The copy itself never touches the game's own queues, command lists or swap chain:
//   * D3D12: our own direct queue, allocator, list and fence on the game's device; MakeResident / Evict
//     around the copy (both reference counted, so the game's residency bookkeeping is unchanged)
//   * D3D11: the immediate context is not thread safe, so the copy runs inside ID3D11Multithread's lock
//     (switched on if the game had it off; it stays on)
// Nothing hooks Present, so DLSS / FSR / XeSS and NVIDIA / AMD frame generation never see this code.
//
// The Real-time 3D Model Sculptor also writes positions back into the same buffer (write()): the game then
// draws, skins and shadows the sculpted mesh. D3D12: the same kind of copy the other way (an upload buffer,
// our own queue, the buffer held in COPY_DEST for the copy); D3D11: UpdateSubresource inside the lock
// (default-usage buffers only; immutable ones cannot be written).
#pragma once

#include "../core/mesh_probe.hpp"

#include <cstdint>
#include <map>
#include <utility>
#include <string>
#include <vector>

namespace uuepbs::gpu
{
    class Readback final : public mesh::GpuBuffers
    {
      public:
        Readback();
        ~Readback() override;
        bool holds(uintptr_t rhi, uint32_t size) override;
        bool fetch(uintptr_t rhi, uint32_t size, std::vector<uint8_t>& out, std::string& why) override;
        std::string api() const override;
        std::string notes() const { return m_notes; }

        // Writes `bytes` bytes at `offset` into the buffer `rhi` (`size`: its size, as for fetch), waited for.
        // Keeps its queue between calls (the sculptor writes while the mouse drags).
        bool write(uintptr_t rhi, uint32_t size, uint32_t offset, const void* data, uint32_t bytes, std::string& why);
        // Several pieces at once (one copy, one wait: a brush touches scattered vertices).
        struct Piece
        {
            uint32_t offset{}; // into the buffer
            uint32_t bytes{};
            const void* data{};
        };
        bool write(uintptr_t rhi, uint32_t size, const std::vector<Piece>& pieces, std::string& why);
        // Whether the RHI object still points at the resource (and place in it) it did when first seen: false once
        // the game has freed and reused it (the mesh's render data was rebuilt), so nothing is written into another buffer.
        bool still_same(uintptr_t rhi, uint32_t size);

      private:
        struct Native
        {
            int api{0};          // 11 or 12; 0 = not a GPU buffer
            void* resource{};    // ID3D11Buffer* / ID3D12Resource* (AddRef'd)
            uint64_t offset{};   // where the buffer starts inside the resource
            uint64_t capacity{}; // bytes from there to the end of the resource
        };
        const Native& resolve(uintptr_t rhi, uint32_t size);
        Native resolve_now(uintptr_t rhi, uint32_t size);
        bool write11(const Native& n, const std::vector<Piece>& pieces, std::string& why);
        bool write12(const Native& n, const std::vector<Piece>& pieces, uint64_t total, std::string& why);
        void release_writer();
        bool fetch11(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why);
        bool fetch12(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why);

        std::map<std::pair<uintptr_t, uint32_t>, Native> m_cache; // (RHI object, size asked for)
        int m_api{0}; // the API seen so far
        std::string m_notes;
        struct Writer12
        {
            void* device{};    // ID3D12Device*
            void* queue{};     // ID3D12CommandQueue*
            void* allocator{}; // ID3D12CommandAllocator*
            void* list{};      // ID3D12GraphicsCommandList*
            void* fence{};     // ID3D12Fence*
            void* upload{};    // ID3D12Resource* (upload heap)
            uint64_t upload_size{};
            uint64_t value{};
            void* event{};
        } m_w12;
    };

    // Which Direct3D runtime the process has loaded ("D3D12", "D3D11", "D3D11 + D3D12", "none").
    std::string loaded_apis();
} // namespace uuepbs::gpu
