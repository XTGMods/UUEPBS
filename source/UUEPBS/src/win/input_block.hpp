// UUEPBS - keeps the game's own input away from the game while the mesh overlay picks vertices
//
// The approach of Otis_Inf's camera tools (IGCS, and UUU's "block input to game"): the game's message pump
// is filtered, below the engine. PeekMessageA/W and GetMessageA/W are swapped in the import tables of the
// game's modules (normal and delay-loaded imports, never in this DLL); while blocking, a keyboard, mouse or
// raw input (WM_INPUT) message for the game window becomes WM_NULL before the game sees it, so no input
// system (legacy, Enhanced Input, CommonUI, a game's own) gets it. XInputGetState hands back a pad with
// nothing pressed. Alt combinations (WM_SYS*) and every other window (this DLL's windows, UE4SS's console)
// are left alone. The game window's mouse messages go to the overlay instead (the game may have the mouse
// captured), and the cursor stays free: the game's ClipCursor / SetCursorPos / ShowCursor(FALSE) /
// SetCursor(NULL) calls are not carried out while blocking (UE's high precision mouse mode hides the cursor
// and holds it in the middle of the window), and what it last asked for is put back afterwards.
//
// The import slots are swapped once, on first use, and stay swapped (like the pose hook's vtable entry, an
// engine thread may be inside a hook at any time); with blocking off the hooks only pass the calls on.
// Not covered: games that poll GetAsyncKeyState / GetKeyboardState, DirectInput or GameInput.
#pragma once

#include <string>

namespace uuepbs::input_block
{
    // Blocks (or stops blocking) the input of the game window `game` (an HWND); its mouse wheel goes to
    // `wheel` meanwhile (the overlay's brush size). Installs the hooks the first time it is turned on, and
    // looks for modules loaded since then each time it is turned on.
    void set(bool on, void* game, void* wheel);
    bool active();
    // "blocking (n import slots in m modules)", "not blocking", or why nothing could be hooked.
    std::string describe();
} // namespace uuepbs::input_block
