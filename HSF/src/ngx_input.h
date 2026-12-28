// The game's own DLSS data, for frame generation. A game that calls DLSS through NGX, with no Streamline, hands the driver's _nvngx.dll its motion vectors, depth, jitter and
// reset every frame. HSF hooks that call, always calls through so the game's real DLSS still runs, and copies the vectors and depth on the game's command list just before it goes on. Direct3D 12 only.
#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <mutex>

struct ID3D11Resource;
struct ID3D11ShaderResourceView;

namespace hsf::ngx {

using LogFunction = void (*)(const char* text);

void Start(LogFunction log);
// Often, from the thread that presents: hooks _nvngx.dll once the game has loaded it.
void Poll();
void Stop(bool process_exiting);
// Asked at each DLSS call, on its thread, before anything is recorded: true means HSF needs no copies of it (the game gives the same data another way, or only Reflex 2
// wants the hooks). The call is still seen by the watch below. Null: every call is copied.
using SkipCopiesFn = bool (*)();
void SetSkipCopies(SkipCopiesFn skip);
// Test only (hidden HSF.ini key NgxDepthShader): depth that could be copied goes through the conversion shader too, so the path D24 and D16
// depth take can be tried in a game whose depth is D32.
void ConvertAllDepth(bool on);

// The state HSF's copies rest in, for whoever reads or tags them. Without PIXEL_SHADER_RESOURCE: a compute list refuses every barrier with that in it, the whole list
// with it (Close gives E_INVALIDARG and nothing of it runs), and a game can make its DLSS calls on async compute.
constexpr D3D12_RESOURCE_STATES COPY_STATE = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// What the last DLSS call gave. The textures are HSF's copies, in COPY_STATE, and hold the data of the last call that has run on the GPU, as HSF's list runs after the game's on the same queue.
struct Frame {
  ID3D12Resource* motion = nullptr;
  ID3D12Resource* depth = nullptr;  // R32_FLOAT, the same size as motion when usable
  uint32_t x = 0, y = 0, width = 0, height = 0;  // the part of the textures in use, which can change every frame with dynamic resolution
  float scale[2] = {};    // DLSS-G's mvecScale
  float jitter[2] = {};   // in pixels of the render size
  bool jittered = false;  // the vectors include the jitter
  bool full_res = false;  // the vectors are at the size of the output, already dilated
  bool depth_inverted = false;
  bool reset = false;
  int flags = -1;         // DLSS's create flags, -1 not known
  uint64_t serial = 0;    // goes up with each call taken
};
// False until a call has been taken. The textures stay alive for at least 16 more calls.
bool Latest(Frame* out);

// The parameter block NGX passes, the same declarations in the same order as the SDK's, so the compiler lays out the same method table.
struct Parameter {
  virtual void Set(const char* name, unsigned long long value) = 0;
  virtual void Set(const char* name, float value) = 0;
  virtual void Set(const char* name, double value) = 0;
  virtual void Set(const char* name, unsigned int value) = 0;
  virtual void Set(const char* name, int value) = 0;
  virtual void Set(const char* name, ID3D11Resource* value) = 0;
  virtual void Set(const char* name, ID3D12Resource* value) = 0;
  virtual void Set(const char* name, void* value) = 0;
  virtual int Get(const char* name, unsigned long long* value) const = 0;
  virtual int Get(const char* name, float* value) const = 0;
  virtual int Get(const char* name, double* value) const = 0;
  virtual int Get(const char* name, unsigned int* value) const = 0;
  virtual int Get(const char* name, int* value) const = 0;
  virtual int Get(const char* name, ID3D11Resource** value) const = 0;
  virtual int Get(const char* name, ID3D12Resource** value) const = 0;
  virtual int Get(const char* name, void** value) const = 0;
  virtual void Reset() = 0;
};
// What the hook does with a DLSS call (the copy before it goes on, handed over at once). Public for the bench test.
void Capture(ID3D12GraphicsCommandList* list, const Parameter* parameters);
// Which NGX feature a handle is (11 frame generation, 1 and 13 DLSS), from the CreateFeature that made it. -1: made before the hooks, so not known for sure.
int FeatureOf(const void* handle);
// How many of the D3D12 calls got hooked; what the bench test checks against the real DLL.
int HookedCalls();
// How many of those calls the driver's _nvngx.dll has (two on newer drivers), and whether _nvngx.dll has been found yet.
int FoundCalls();
bool Loaded();
// Try the hooks that did not go in again on the next Poll (RESCAN). Hooks already in stay.
void Rescan();

// For Reflex 2's warp (reflex2/feed.cpp), which works on the game's own NGX context: it sees each Direct3D 12 call that goes through the hooks, and makes its own
// calls past them. While a watch is set, every call into NGX holds CallMutex, so the warp's calls on the present thread never meet a game render thread's in there.
constexpr size_t WATCH_BYTES = 192;
struct Watch {
  // `bytes` (WATCH_BYTES, aligned to 16): what `before` keeps for `after` of the same call, as calls can nest.
  void (*before)(const void* handle, const Parameter* parameters, void* bytes);
  void (*after)(ID3D12GraphicsCommandList* list, const void* handle, const Parameter* parameters, int result, const void* bytes);
};
// Each feature made, from the start of the run and with no watch set: a call only says which handle it is for, and what its parameters hold cannot tell the kind
// (Streamline gives DLSS and frame generation the same parameter block).
using CreatedFn = void (*)(int feature, const Parameter* parameters, const void* handle);
void SetCreated(CreatedFn created);
void SetWatch(const Watch* watch);  // null: none. What it points at stays valid.
std::recursive_mutex& CallMutex();
// The way into NGX past HSF's hooks, and _nvngx.dll itself. False until the hooks were tried.
struct CoreCalls {
  void* module;    // HMODULE
  void* create;    // NVSDK_NGX_D3D12_CreateFeature
  void* evaluate;  // NVSDK_NGX_D3D12_EvaluateFeature
};
bool Core(CoreCalls* out);
// HSF's own calls through the front door: the exports themselves, so they pass every other add-on's hook in the same order as the game's calls (another DLSS
// add-on can hold its own lock at the export; taking CallMutex first and then calling past it would wait on that lock while a game thread inside it waits on
// CallMutex). From reflex2warp v0.7.2 by JeanueOW (MIT). False where HSF's hook did not go in: then the caller holds CallMutex itself, as before.
struct FrontDoor {
  void* create;    // the export; HSF's hook is in it
  void* evaluate;
};
bool Front(FrontDoor* out);
// While one is alive on a thread, HSF's hooks treat that thread's calls as HSF's own: CallMutex is held, nothing is copied or counted.
class OwnCall {
 public:
  OwnCall();
  ~OwnCall();
  OwnCall(const OwnCall&) = delete;
  OwnCall& operator=(const OwnCall&) = delete;
};

// Each DLSS feature made through HSF's hooks this run (NGX feature number: 1 DLSS super resolution, 11 frame generation, 13 ray
// reconstruction), with the file name of the module that called, and how often. For the menu's MOD STACK.
enum MadeApi { MADE_D3D12 = 0, MADE_D3D11 = 1, MADE_VULKAN = 2 };
struct MadeFeature {
  int feature;
  int api;  // MadeApi
  uint32_t count;
  wchar_t caller[64];
  wchar_t path[260];  // the calling module's full path, empty when unknown
};
int MadeFeatures(MadeFeature* out, int max);
// Notes one feature made, from a create hook (D3D12, D3D11 and Vulkan's, ngx_vk.cpp). `caller`: an address in the calling module.
void NoteMade(int feature, int api, void* caller);

// Direct3D 11: a mod that adds DLSS to a D3D11 game (Luma) calls NGX's D3D11 functions. HSF hooks them the same way, always calls through, and
// copies the vectors and depth on the same context just before each call goes on.
void Start11(LogFunction log);
void Poll11();  // often, from the thread that runs the effects
void Stop11(bool process_exiting);
// What the last D3D11 DLSS call gave: views of HSF's copies, alive until the next call of another size or format.
struct Frame11 {
  ID3D11ShaderResourceView* motion = nullptr;
  ID3D11ShaderResourceView* depth = nullptr;
  uint32_t x = 0, y = 0, width = 0, height = 0;  // the part of the vectors in use
  float to_pixels[2] = {};  // NGX's MV.Scale: a vector times this is in pixels of the part in use
  float jitter[2] = {};     // in pixels of the render size
  bool jittered = false;    // the vectors include the jitter
  bool reset = false;
  uint64_t serial = 0;  // goes up with each call taken
};
bool Latest11(Frame11* out);

}  // namespace hsf::ngx
