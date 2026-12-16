#pragma once
// ID3D11Device::CreatePixelShader hooked: every pixel shader made in the process from then on is known by the digest its DXBC
// container carries (sim::ShaderDigest) and by the device that made it. The game's own shaders are told by that content, whatever
// sits between the game and the screen (simulation/shader_identity.h has the why; the design notes the plan).
//
// The game's raindrop shader is known by a digest built in (measured in the games) or LEARNT on this PC where the frame's
// structure shows it (FrameTracker, the game's raindrop pass) and kept in a file beside the plugin. What rests on it
// (the design notes 27): the raindrop draws known from the shader's creation on (FrameTracker), the game's device told by
// that shader bound on a context that is not the followed one (d3d11_hooks.cpp, Plugin::LookForGameDevice), and the frames in
// which the game drew its own raindrops (sim::WaterFaultMonitor: where the plugin's water is owed).

#include <atomic>
#include <cstdint>
#include <string>

#include "simulation/shader_identity.h"

namespace rr::hooks {

// Hooks ID3D11Device::CreatePixelShader of the system's Direct3D 11: the address comes from a probe device made through
// system32\d3d11.dll itself (a d3d11.dll proxy in the game's folder is gone around; every device of the system's implementation
// shares the function, and a proxy's wrappers end up calling it). False: not hooked (logged) - the plugin works as before.
bool InstallShaderHooks();
// The game's raindrop shader, as it is made, swapped for one that draws nothing (config [Glass] BlankGameDrops). Before the
// game makes it: set from the configuration before the hooks go in.
void SetBlankGameDrops(bool on);

struct ShaderIdentity {
    sim::ShaderDigest digest;
    void* device = nullptr; // the device that made it (identity only; a proxy's wrapper of that device is another pointer)
};
// What is known of a pixel shader object (any thread). False: made before the hook went in, or not through the hooked function
// (a proxy that hands the game wrapped shader objects).
bool ShaderIdentityOf(const void* pixelShader, ShaderIdentity& out);

// The file the game's shaders are learnt into (read at once) and the game they are seen in ("eurotrucks2 1.62.3.3").
void SetGameShaderStore(const std::wstring& path, const std::string& game);
// The frame's structure showed this pixel shader to be one of the game's (render thread): learnt by its digest, logged, saved.
void LearnGameShader(const void* pixelShader, sim::GameShader kind);
// A pixel shader's kind by its digest (Unknown: not one of the known ones, or no identity). Any thread.
sim::GameShader GameShaderKind(const void* pixelShader);
// A raindrop draw the frame's structure recognised (render thread): counted by whether its shader's digest already told it.
void NoteRaindropDraw(const void* pixelShader);

// Whether a pixel shader OBJECT is one of the game's raindrop shaders, by its content: known from its creation when its digest
// was known then (built in, or learnt in an earlier session), from LearnGameShader otherwise. For the hooks' hot paths - a
// state call's, a draw's: nothing but a load while no such object exists, a few compares after. Any thread.
extern std::atomic<int> g_raindropObjectSlots;
bool IsRaindropObjectSlow(const void* pixelShader);
inline bool IsRaindropObject(const void* pixelShader) {
    return pixelShader && g_raindropObjectSlots.load(std::memory_order_relaxed) > 0 && IsRaindropObjectSlow(pixelShader);
}
// One line for the log's minute report, counted since the last call.
std::string ShaderReport();

} // namespace rr::hooks
