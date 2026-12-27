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

      private:
        struct Native
        {
            int api{0};          // 11 or 12; 0 = not a GPU buffer
            void* resource{};    // ID3D11Buffer* / ID3D12Resource* (AddRef'd)
            uint64_t offset{};   // where the buffer starts inside the resource
            uint64_t capacity{}; // bytes from there to the end of the resource
        };
        const Native& resolve(uintptr_t rhi, uint32_t size);
        bool fetch11(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why);
        bool fetch12(const Native& n, uint32_t size, std::vector<uint8_t>& out, std::string& why);

        std::map<std::pair<uintptr_t, uint32_t>, Native> m_cache; // (RHI object, size asked for)
        int m_api{0}; // the API seen so far
        std::string m_notes;
    };

    // Which Direct3D runtime the process has loaded ("D3D12", "D3D11", "D3D11 + D3D12", "none").
    std::string loaded_apis();
} // namespace uuepbs::gpu
