// UUEPBS - finds a skeletal mesh's render data in the game's memory (prototype)
//
// None of what the overlay needs is reflected (no UPROPERTY), and its layout changes between engine
// versions, so nothing is read at a fixed offset. Instead every structure is recognised by what it holds:
//
//   USkeletalMesh            a pointer to FSkeletalMeshRenderData, whose first array (TIndirectArray) holds
//                            1..8 FSkeletalMeshLODRenderData pointers
//   FSkeletalMeshLODRenderData  an array of render sections: material index, first index, triangle count,
//                            first vertex, vertex count, bone map (indices below the skeleton's bone count),
//                            laid out back to back (each section starts where the last one ended)
//   vertex / index / skin weight buffers  RHI buffer objects whose header holds the byte size that the
//                            sections predict: 12 * vertices (positions), 2 or 4 * 3 * triangles (indices),
//                            vertices * stride (weights), 4 * vertices (variable-influence lookup)
//   RefBasesInvMatrix        an array of bone-count 4x4 matrices whose last column is (0, 0, 0, 1)
//
// Every candidate is then read and checked (positions look like a body, every index stays in its section,
// every influence list sums to full weight), so a wrong guess is dropped instead of drawn.
//
// The GPU side is behind GpuBuffers (win/gpu_readback.hpp on Windows, a fake in tests/test_mesh.cpp).
#pragma once

#include "mesh_data.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace uuepbs::mesh
{
    using Reader = bool (*)(uintptr_t address, void* out, size_t size);

    class GpuBuffers
    {
      public:
        virtual ~GpuBuffers() = default;
        // True when `rhi` is an RHI buffer object of this game's graphics API that holds `size` bytes.
        virtual bool holds(uintptr_t rhi, uint32_t size) = 0;
        // Copies `size` bytes of that buffer back to the CPU (one GPU copy, waited for).
        virtual bool fetch(uintptr_t rhi, uint32_t size, std::vector<uint8_t>& out, std::string& why) = 0;
        virtual std::string api() const = 0;
    };

    struct ProbeResult
    {
        bool ok{};
        Lod lod;
        int lod_index{-1};
        int lod_count{0};
        std::vector<Mat> bind_inverse; // RefBasesInvMatrix (empty when not found: use the reference pose)
        std::string source;            // "GPU (D3D12)", "CPU copy", ...
        // where the positions were read: the RHI buffer the game draws from (the sculptor writes back into it)
        uintptr_t positions_rhi{};
        uint32_t positions_bytes{};
        bool positions_on_gpu{};
        std::string report;            // what was found where, for UUEPBS.log
    };

    // `bones`: the mesh's bone count (from Lua). `wanted_lod` < 0: the first LOD whose buffers are resident.
    // `gpu` may be null (CPU copies only).
    ProbeResult probe(uintptr_t mesh, int32_t bones, Reader read, GpuBuffers* gpu, int wanted_lod = -1);
} // namespace uuepbs::mesh
