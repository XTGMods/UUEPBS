# Mesh overlay and Real-time 3D Model Sculptor

Read a character mesh's vertices and bone weights out of the running game, draw them over the character,
pick vertices by bone weight or with a brush, sculpt the selection (move, rotate, scale) and save the result
as a morph of the costume. The tab is called **Real-time 3D Model Sculptor** (it was "Morphs").

Status: **prototype, off by default** (`MeshOverlay = true` in `config.lua`, then restart the game).
Reading, picking and the input block work in Wuchang (UE 5.1). The sculptor is built and host tested, not yet
tried in a game. Nothing is specific to one game.

## How it works

1. **Lua** (`Scripts/uuepbs_meshview.lua`) reports, a few times a second while the overlay is on, the picked
   mesh component, its mesh asset, the player camera manager, and what the engine says about them
   (`K2_GetComponentLocation/Rotation/Scale`, `GetCameraLocation/Rotation`, `GetFOVAngle`). Bridge line `mview`.
2. **The DLL finds the mesh data** (`core/mesh_probe.cpp`). None of it is reflected and its layout differs
   between engine versions, so nothing is read at a fixed offset. Each structure is recognised by its contents:
   - `USkeletalMesh` → a pointer to `FSkeletalMeshRenderData` → its `LODRenderData` array (1..8 LOD pointers)
   - in a LOD, the render sections: material, first index, triangle count, first vertex, vertex count and bone
     map (values below the skeleton's bone count), back to back (each starts where the last ended)
   - RHI buffer objects whose header carries the size the sections predict: `12 × vertices` (positions),
     `3 × triangles × 2 or 4` (indices), `vertices × stride` (skin weights), `4 × vertices` (variable-influence lookup)
   - `RefBasesInvMatrix`: bone-count 4×4 matrices whose last column is (0, 0, 0, 1)
3. **The data is read back once** (`win/gpu_readback.cpp`). Cooked games throw away the CPU copy of their
   vertices after uploading them, so the GPU has the only complete copy. The Direct3D resource behind each RHI
   buffer is found without symbols (only objects whose vtable lies in `d3d11.dll` / `d3d12.dll` /
   `D3D12Core.dll` are ever called, and only through `QueryInterface` first). Then:
   - D3D12: our own direct queue, allocator, command list and fence on the game's device; one
     `CopyBufferRegion` into a readback buffer; `MakeResident` / `Evict` around it (both reference counted)
   - D3D11: the immediate context is not thread safe, so the copy runs inside `ID3D11Multithread`'s lock
   - a CPU copy is used instead when the mesh keeps one (`bAllowCPUAccess`)
4. **Every candidate is checked** before it is used: positions must look like a body, every index must stay in
   its section, every vertex's influences must sum to 255 (or 65535), point into its section's bone map and not
   name a bone twice. The skin weight format (8 or 16 bit indices and weights, 1..12 influences, or variable
   influences) is worked out from the data the same way, so no engine version is assumed.
5. **Every frame** (`win/mesh_overlay.cpp`, own thread, 30 fps by default) the overlay reads the live
   component-space pose (the same buffer the pose hook edits, so slider edits show), `ComponentToWorld` and the
   camera's POV natively (found once by matching Lua's numbers), skins the mesh on the CPU (linear blend, like
   the engine), projects it with the game's camera, hides the far side with a small CPU depth buffer built
   from the mesh's own triangles, and draws points or a wireframe, a bone's weights as a blue→red heat map, the
   selection, and the brush.
6. **The Morphs tab** (`ui/morphs_view.cpp`) has the controls: show, which mesh, points or wireframe, hide the
   back, opacity, LOD, the bone whose weights are shown, "select every vertex weighted at least X to this bone",
   pick mode (left button adds, right button removes, wheel sizes the brush), clear / invert, what the selection
   is weighted to, and export of the selected vertex indices (`UUEPBS Presets\_mesh_selections\`).

Console: `ubs mesh [on|off|read|pick|points|wire|lod <n>|bone <name>]`. What the finder saw goes to
`native\UUEPBS.log` ("mesh overlay: reading ...") and to the tab's "What was found in the game's memory".

## DLSS, FSR, XeSS and frame generation

The overlay is **not drawn into the game's frames**. It is a separate layered, click-through, top-most window
over the game's client area, filled on the CPU and handed to the desktop compositor with `UpdateLayeredWindow`
(the same approach as the slider window's CPU renderer). It has no Direct3D device or swap chain of its own,
and nothing hooks `Present`.

| Concern | What happens |
|---|---|
| DLSS / FSR / XeSS upscaling | No conflict. Projection uses the output window size and the game thread's camera; the internal render scale does not matter. The camera POV has no TAA / upscaler jitter (that is added later, in the renderer), so the overlay does not shimmer. |
| NVIDIA DLSS frame generation (Streamline), AMD FSR 3/4 frame generation, AFMF, Lossless Scaling | No conflict with their swap chain proxies: we never touch the game's swap chain or queues. The interpolated frames are not in our window, and our window is not interpolated. |
| Latency with frame generation | The game thread is 1 to 3 frames ahead of what is on screen, and frame generation adds about one more real frame. While the camera or the character moves, the overlay **leads** the image a little; when they stand still (as when picking) it matches. |
| Independent flip / overlays | While the overlay is visible, Windows has to compose it over the game, so a borderless game can drop out of independent flip (as with any overlay, such as Discord or the Xbox Game Bar). That can add a frame of latency and, with frame generation, occasionally uneven pacing. It only happens while the overlay is shown. |
| Exclusive fullscreen (D3D11 games) | A top-most window over exclusive fullscreen is hidden or forces a mode switch. Use borderless or windowed. D3D12 games have no real exclusive mode. |
| ReShade, RTSS, Steam overlay, OptiScaler | They hook swap chains; the overlay has none, so they neither draw onto it nor see it. |
| The one-time GPU readback | Runs on its own D3D12 queue (Streamline and FSR only proxy the game's present queue). The source buffers are static (not written after loading) and are read in a read state, so the copy does not race the game. With D3D11, the copy takes the context lock for a moment (a single hitch when you press Read mesh). |
| Reflex / Anti-Lag 2 | Not affected: no Present or input hooks. |

Known risks of the readback, for testing:

- **D3D12 resource state**: the copy assumes the static vertex buffers sit in a read state that includes
  `COPY_SOURCE` (UE keeps static buffers in `GENERIC_READ` or similar). The D3D12 debug layer would complain if
  not; real drivers read buffers in any read state. If a game crashes on "Read mesh", this is the first suspect.
- **D3D11**: multithread protection is switched on for the context if the game had it off, and stays on (a
  small per-call cost for the rest of the session).
- **Vulkan games** are not supported (positions come only from a CPU copy, if the mesh keeps one).

## Game input while picking

With **Block game input while picking** on (the default), Pick mode keeps the game's own input away from it,
the way Otis_Inf's camera tools (IGCS, UUU's "block input to game") do it: below the engine, at the message
pump. `win/input_block.cpp` swaps `PeekMessageA/W`, `GetMessageA/W` and `XInputGetState` in the import tables
(normal and delay-loaded) of the game's modules, not in this DLL and not in Windows' own DLLs. While blocking:

- a keyboard, client-area mouse or raw input (`WM_INPUT`) message addressed to the game window (or a child of
  it) becomes `WM_NULL` before the game's pump hands it on, so no input system sees it (legacy input,
  Enhanced Input, CommonUI, a game's own); the mouse wheel is passed to the overlay (brush size);
- `XInputGetState` returns a connected pad with nothing pressed;
- the cursor stays free: a UE game in "game only" input captures the mouse while its window has focus (UE's
  high precision mouse mode: cursor hidden, clipped to the window, held in the middle). The game thread's
  `ClipCursor`, `SetCursorPos`, `ShowCursor(FALSE)` and `SetCursor(NULL)` are not carried out meanwhile, its
  mouse messages go to the overlay, and what it last asked for is put back when blocking ends. Without
  this the cursor lagged (pulled back to the middle every frame) or did not move at all with the slider
  window on another monitor (Wuchang, any UE game).

Closing the slider window turns the overlay and Pick mode off, which ends the block.

Left alone: `WM_SYS*` keys (Alt+Tab, Alt+F4, Alt+Enter), every other window (the slider window and the overlay
are top-level windows with their own message loops in this DLL, the UE4SS console). Unlike a process-wide
hook this never starves UUEPBS's own window; but another tool's process-wide block (UUU) still would, so
turn that one off while picking. Pick mode off, the overlay off or the game losing the front gives the
input back at once; `ubs mesh unblock` turns Pick mode off from the console. The import slots stay swapped
after the first use (an engine thread can be inside a hook at any time); the hooks then only pass calls on.

Not covered: games that poll `GetAsyncKeyState` / `GetKeyboardState`, or read DirectInput or GameInput (UE
5.4+'s optional GameInput plugin). A key held while blocking starts is still down for the game until it is
pressed again.

## Sculpting (first version)

In Pick mode, with the mouse over the game:

| Action | Mouse | Keys (as in Blender) |
| --- | --- | --- |
| Move the selection | Shift + left drag | G, then move the mouse |
| Rotate it | Shift + middle drag (right = clockwise) | R, then go round the pivot |
| Scale it | Shift + wheel (10 % a notch) | S, then away from / towards the pivot |
| Hold to a world axis | | X / Y / Z during G / R / S (again: free) |
| Keep / cancel | let go of the button | click or Enter / right click or Esc |
| Undo / redo | | Ctrl+Z / Ctrl+Y or Ctrl+Shift+Z |

- The pivot is the selection's mean point; free moves and rotations are in the camera's plane, like Blender.
- The change is made in the world the player sees and taken back into each vertex's reference pose through
  the inverse of its own blended skinning matrix (`core/mesh_sculpt`), so it rides along with every pose
  afterwards, as a morph target does.
- Undo keeps 10 steps; wheel notches in a row are one step. The keys (Ctrl+Z included) only work while the
  UUEPBS window is open, and not while one of its text fields has the keyboard. On the sculptor tab Ctrl+Z
  undoes the sculpt; on the other tabs it still undoes slider edits (that undo existed already).
- Each mesh keeps its sculpt while the game runs (by its positions: switching meshes and back keeps it).
- Reset sculpt, Undo / Redo, Load / Save and the game's-mesh toggle also work with the overlay off (for the
  mesh read last); only the mouse and key tools need the overlay and Pick mode.
- **Show it on the game's mesh** (on by default, experimental): the sculpted positions are written into the
  mesh's own GPU position buffer, the one they were read from, so the game draws, animates and shadows the
  sculpt (GPU skinning and the skin cache both read that buffer; morph targets still go on top). Only the
  runs of vertices that changed are written (runs closer than 32 vertices joined, at most 64 a write, all in
  one copy), ~30 times a second, ~60 while the mouse drives the mesh. D3D12: an upload
  buffer copied on our own queue, the buffer held in `COPY_DEST` for the copy (from `GENERIC_READ`, the
  untracked read state static buffers sit in); D3D11: `UpdateSubresource` inside the multithread lock
  (default-usage buffers only, immutable ones are refused). Off puts the mesh back as it was read.
- Before every write the RHI buffer object is checked to still point at the same Direct3D resource and
  place in it; once the game rebuilds the mesh (level or costume change) nothing is written, and **Read mesh
  again** puts the sculpt on the new buffer. Read again while sculpted, a mesh is recognised by its buffer, so
  the sculpted positions are not mistaken for the original ones.
- Not updated yet: normals and tangents (lighting is the old shape's), other LODs (a far-away character
  switches to LOD 1 unsculpted), the overlay's own drawing of morph targets.

### Foundations for the brushes (Phase 0 of the quasi-Blender plan)

- **Seams move as one.** A mesh as the GPU holds it splits a point of the surface into several vertices
  wherever its triangles need different data (UV seams, hard edges, section borders). When a mesh is read,
  vertices at the same reference position (within 0.001 cm) are welded into one point (`core/mesh_topology`;
  the log says how many points are split). The brush selects whole points and every transform moves them
  whole, so a seam never opens. The tab shows how many seam points the mesh has.
- **Topology**: each point's neighbours (by triangle edges, across seams) and triangles, and normals in any
  pose, for Smooth, Clay, Grab and "connected only" proportional editing later.
- **Surface picking**: the CPU depth buffer also keeps the nearest triangle per cell, so the point and normal
  under the cursor are known (perspective-correct, smooth over welded points). In Pick mode a short cyan line
  shows that normal under the cursor: where a brush will paint.
- **Stroke undo**: `Sculpt` takes brush strokes (`stroke_begin` / `stroke_set` / `stroke_end`); a stroke is one
  of the 10 undo steps, Ctrl+Z during one drops it.
- **Nanite**: Lua sends whether the mesh is drawn by Nanite (its `NaniteSettings.bEnabled`, UE 5.5+, with
  `r.Nanite` not 0). For such a mesh the sculptor is off: nothing is moved or written, and the tab says why.
  It comes back by itself once Nanite is off, since Lua reports it with every sample.

### Saved morphs

**Save as morph** writes the vertices that moved to
`<presets>\_library\morphs\<costume key>\<name>.ubsmorph` and lists it with the costume worn in
`<presets>\_library\costumes.json` (a `"morphs"` array next to the costume's `"preset"`, which may be `""`):
name, file, mesh asset path, mesh label, LOD, vertex count, positions CRC, delta count, slider range
(`min` 0, `max` 1). It needs per-costume presets (`CostumePresets`), since morphs belong to a costume.
**Load** puts a saved morph back on the mesh as read (one undo step); a morph made on other positions (a mod
update, a replacer, another LOD) is refused instead of drawing spikes. Selections stay `.txt` files
(`_mesh_selections`).

The `.ubsmorph` file (`core/morph_file.hpp`), little-endian, version 1:

| Offset | Size | |
| --- | --- | --- |
| 0 | 8 | `UBSMORPH` |
| 8 | 4 | version (1) |
| 12 | 4 | header size: where the deltas start (40 + path, rounded up to 4) |
| 16 | 4 | LOD |
| 20 | 4 | vertex count of that LOD |
| 24 | 4 | CRC32 of the reference positions as read (float x y z per vertex) |
| 28 | 4 | delta count |
| 32 | 4 | flags (bit 0: normal deltas) |
| 36 | 4 | mesh path length, then the path (UTF-8), zero-padded to 4 |
| header | 28 each | uint32 vertex, float3 position delta, float3 normal delta (UE's `FMorphTargetDelta` fields) |
| end - 4 | 4 | CRC32 of every byte before it |

Written atomically (a temporary file, then renamed over the old one). Normal deltas are the change of the
area-weighted vertex normals, so a vertex next to a moved one can have a normal delta and no position delta.

## Known limits of the prototype

- Morph targets (and cloth, and anything the game does in a mesh deformer) are not applied to the drawn
  vertices: the overlay shows the skinned base mesh. Weights and picking are unaffected.
- Only the picked mesh hides itself. Hair, clothes on other meshes and the scene do not hide its vertices.
- The game's FOV is taken as horizontal (UE's default, "maintain X FOV"). A game that keeps the vertical FOV,
  or letterboxes, will draw the overlay a bit too wide or tall.
- The LOD read is the first resident one (normally LOD 0), not necessarily the one being drawn.
- Costume pieces on a skeleton of their own (Wuchang's jacket, hands and pants) are offered as "view only":
  the overlay shows and picks them, nothing edits them. When such a piece has no pose of its own (UE leader
  pose), it follows the main mesh by bone name; bones the main mesh lacks keep their bind offset to the
  parent, so simulated parts (cloth, physics chains) are drawn at rest.

## What to try (Stellar Blade first)

1. `MeshOverlay = true` in `config.lua`, start the game, load a save.
2. Open the window (F6), Morphs tab, tick **Show the overlay**. The state line should say *showing*, with the
   vertex count and "from GPU (D3D12)".
3. Pick a bone (e.g. a thigh) under **Bone weights**: the heat map should sit on that part of Eve.
4. Pick mode on, brush over a part, check the selection table.
5. If anything fails, send `native\UUEPBS.log` (the "mesh overlay:" lines list every offset that was found).

## Next steps

- Soft selection (falloff from the selection's edge), push along the normal, symmetry.
- A slider per saved morph (the range is already in the JSON).
- Normals / tangents written with the positions; every LOD; loading saved morphs automatically per costume.
- Applying morphs the engine's own way (instead of writing the base positions): the engine's morph buffers are built from `UMorphTarget` data when the
  mesh's render resources initialise; a runtime morph needs either a new `UMorphTarget` plus a render resource
  rebuild, or writing deltas into the GPU skin cache. This is the hard part and needs its own investigation.
- Normals (from the tangent buffer) for back-face culling and "push along the normal".
