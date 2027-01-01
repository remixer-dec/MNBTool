---
name: mount-and-blade-warband-engine-mod-maker
description: Create or update Mount & Blade Warband engine mods for M&BTool with the public ModFramework SDK. Use for mod manifests, game function or import hooks, and symbol or assembly lookups in the original ARMv7 game library.
---

# Mount & Blade Warband Engine Mod Maker for M&BTool

## Get the original game library

Check the paths the user provided first. Otherwise, search from the workspace root
or a folder the user points you to. For example, run:

```sh
rg --files --hidden --no-ignore -g '!**/.git/**' -g 'libMBExpMobile.so'
```

Use `readelf -h` or `llvm-readelf -h` to confirm the file is a little endian `ELF32`
shared object with `Machine: ARM`. Use the ARMv7 library for the game build the mod
targets, including when the mod also builds for translated ARM64. If several copies
fit the architecture, confirm which build the user is targeting.

If the library is missing, ask the user for `libMBExpMobile.so` from their ARMv7 APK
or for the local path to that APK. Explain that APKs are ZIP archives and the file is
normally at `lib/armeabi-v7a/libMBExpMobile.so`. For a supplied APK, check the entry
with `unzip -l` and extract it to a local work directory outside the mod package and SDK:

```sh
unzip -p "$armv7_apk" lib/armeabi-v7a/libMBExpMobile.so > "$lookup_dir/libMBExpMobile.so"
```

Check the extracted ELF header before using the file. While waiting for the library,
read the SDK and work on parts of the mod that can be written without it. Leave
game offsets, signatures, and expected bytes to verify against the supplied file.

## Find symbols and inspect the original assembly

Use the existing Android NDK LLVM tools if available. They are in
`$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/<host-tag>/bin`. GNU `nm` and `readelf`
can also read the ELF tables. Use an ARM capable build such as
`arm-linux-gnueabi-objdump` if `llvm-objdump` is unavailable. Check `objdump -i`
before using a generic host `objdump` for ARM disassembly.

### Make a local lookup index

Set `game_so` to the verified library and `lookup_dir` to a local work directory
for that game build. Keep the index outside the SDK and mod package. Save the raw
and readable symbol names and the assembly as text you can search again later.

```sh
mkdir -p "$lookup_dir"
llvm-nm --dynamic --defined-only --numeric-sort --demangle "$game_so" > "$lookup_dir/dynamic-symbols.txt"
llvm-readelf --symbols --wide "$game_so" > "$lookup_dir/elf-symbols.txt"
llvm-objdump -d --demangle "$game_so" > "$lookup_dir/assembly.txt"
```

Set `symbol_query` to a function or class name, or to an address as it appears in the
listing. Search with `rg -n -F -e "$symbol_query" "$lookup_dir"/*.txt`. Use a separate
directory or rebuild the index when you switch to a different game library.

Use demangled names to find candidates and keep the raw mangled name for symbol
lookups in the mod. A stripped library may have only dynamic symbols. A missing
name does not establish an address. Use known call sites or other evidence from
the same binary to locate internal functions.

### Inspect a function or call site

Set `start` and `stop` to the ELF virtual addresses that bound the function or call
site you want to inspect. Use the even instruction address for an ARM ELF symbol
whose low bit marks a Thumb entry. Preserve the instruction mode when reading the
listing.

```sh
llvm-objdump -d --demangle --start-address="$start" --stop-address="$stop" "$game_so"
```

Check the entry, nearby callers, and argument and return handling before choosing
a hook or prototype. An import hook needs a call through the caller's PLT/GOT.
Inspect its call site and relocations with `llvm-readelf --relocations --wide`.
A function hook needs a verified callable entry. A branch destination inside the
function does not qualify. Keep ELF virtual addresses separate from raw file offsets.
If you need to read original bytes directly, use `llvm-readelf --program-headers`
to find the file backed `LOAD` segment and calculate `p_offset + (address - p_vaddr)`
for that segment.

## Write the mod with the public SDK

- Read the [ModFramework README](../../README.md) for the manifest, game build
  declarations, hook and patch rules, game memory access, and dual ABI builds.
  Use [mod_api.h](../../mod_api.h) for exact API types and entry point signatures.
- Read the [demo mod source](../../demo-mod/mod.cpp) and its
  [manifest](../../demo-mod/manifest.json) together for a working `CHAIN` import
  hook. The README's **Automatic game hooks** example covers game function hooks.
- Keep game addresses in `uint32_t` and use typed field reads for game memory.
  Pointer slots stay four bytes on both targets. Use `uintptr_t` for native
  addresses and count/index accessors for game pointer collections. Never narrow a
  native pointer to `uint32_t`: keep the pointer, or store the game address you read it
  from. Check game-table indexes against the table's count.
- Build engine mod packages with [build-mod.sh](../../build-mod.sh) using the ABI the
  user needs. Use `ANDROID_ABI=both` when the package targets both launchers.

## Design the mod

Describe in one sentence what will change for the player, then find the closest row.
A larger mod can combine several.

| The mod should | Attach to | How it works |
| --- | --- | --- |
| Change a game option | No hook | [`gameConfig`](../../README.md#game-configuration) in the manifest. |
| Add a button or key | No hook | [`controls`](../../README.md#custom-touch-buttons) in the manifest, with `define_callback_action` from [controls_api.h](../../controls_api.h) if it should run the mod's own code. |
| React to an event (sound, vibration, log) | The function that applies the event | Read the value before and after calling the original, and act on the difference. |
| Fix one wrong result | The function that produces it | Recognise the faulty call by its arguments and correct it. Pass all others through unchanged. |
| Change rules or physics | The mission tick (the battle's update function) and the function that applies the result | Collect what is affected during the tick, then apply the effect through the game's own damage or movement code. |
| Change how existing things look | `glShaderSource`, the OpenGL call that receives each shader's text | Change the text with [`edit_text`](../../README.md#templates-and-text-edits). Pass shaders the mod does not recognise through unchanged. |
| Draw new things | A game-thread function and a render-thread function | The first collects what to draw and where, the second draws it. |
| Change one constant | The instruction or data that holds it | [`patch_bytes`](../../README.md#changing-the-game-hooks-and-patches), if no function hook can do it. |

If two designs work, take the one with fewer hooks and less state to keep. In the public
library,
[Fire Damage](../../../mods/fire-damage/README.md) and
[Water Physics & Drowning](../../../mods/water/README.md) are complete mods that
change rules and physics.

### SDK calls used in this guide

All of them are members of the `api` table passed to `mod_start`, declared in
[mod_api.h](../../mod_api.h).

| Call | What it does | Details |
| --- | --- | --- |
| `hook_function` | Runs the mod's function in place of a game function and stores a pointer for calling the original. | [Hooks and patches](../../README.md#changing-the-game-hooks-and-patches) |
| `hook_import` | Does the same for a system library function the game calls, such as `eglSwapBuffers` or `glShaderSource`. | [Hooks and patches](../../README.md#changing-the-game-hooks-and-patches), [demo mod](../../demo-mod/mod.cpp) |
| `patch_bytes` | Replaces a few bytes of game code after checking the current ones. | [Hooks and patches](../../README.md#changing-the-game-hooks-and-patches) |
| `resolve_game_address` | Turns an offset in the game library into a checked pointer, or NULL. | [Game addresses](../../README.md#game-addresses), [Calling game functions](../../README.md#calling-game-functions) |
| `resolve_mod_symbol`, `is_mod_active` | Get a function or data another mod exports, or ask whether that mod is active. | [Working with other mods](../../README.md#working-with-other-mods) |
| `render_template` | Fills values into a text. Used for log lines and shader code, since there is no `snprintf`. | [Templates and text edits](../../README.md#templates-and-text-edits) |
| `edit_text` | Finds given lines in a text and inserts or replaces code there, in a copy. Returns NULL if a required line is missing. | [Templates and text edits](../../README.md#templates-and-text-edits) |
| `log` | Writes a line to the Android log under the tag `ModFramework`. | [Writing a mod](../../README.md#writing-a-mod) |

Every hook also declares a behavior. With `CHAIN` the mod always calls the original, so
several mods can hook the same function. Use `REPLACE` or `EXCLUSIVE` only when the
original must not run or no other mod may hook it: both can conflict with other mods.

### Find the right function

1. Search the symbol index for words that describe the feature, such as `blow`,
   `missile`, `tick` or `setup_slot`, and make a short list of candidates.
2. Find the callers of each candidate by searching the assembly for its address:
   `rg -n 'bl\s+(0x)?97dec\b' "$lookup_dir/assembly.txt"`. The callers show
   when the function runs and what else a hook on it would affect. If there are none, it
   is probably called through a pointer or a virtual table.
3. Find the code that uses a structure field by searching for the field's offset.
   `llvm-objdump` prints large offsets in decimal: for health at `0x5c98`, run
   `rg -n '#23704\b' "$lookup_dir/assembly.txt"`. Other structures can have a field at the
   same offset, so check which object each match reads.
4. Confirm what a field means in two places: where it is written and where it is used.
5. Look the address up in [PRESHIPPED_HOOKS.txt](../../PRESHIPPED_HOOKS.txt) to see which
   preshipped mods already hook it. Sharing it works if every hook there uses `CHAIN`.
6. Test the choice before building on it. Make a first version that only logs, trigger
   the event once in the game, and compare the log with what happened.

### Start from a working function hook

This complete mod logs the damage the player takes. It follows the "React to an
event" row. Check its offsets against the user's library before reusing them.

```json
{
  "schemaVersion": 1,
  "id": "example.damage-log",
  "name": "Damage Log",
  "version": "1.0.0",
  "modAbi": 1,
  "gameBuilds": ["default"],
  "hooks": [
    { "id": "blows", "mechanism": "SHADOWHOOK_UNIQUE", "behavior": "CHAIN",
      "target": "libMBExpMobile.so", "offset": "0x97dec" }
  ]
}
```

```cpp
#include "mod_api.h"

extern "C" void* memcpy(void* to, const void* from, size_t bytes);
extern "C" void free(void* pointer);

namespace {
constexpr const char* kGame = "libMBExpMobile.so";
constexpr size_t kMissionPlayer = 0x78;  // the player's agent id, -1 when there is none
constexpr size_t kAgentId = 0x8;
constexpr size_t kAgentHealth = 0x5c98;

using HandleBlows = void (*)(void* agent, float seconds);  // Agent::handle_blows(float)
const mf_api_v1* g_api = nullptr;
const mf_mod_context_v1* g_context = nullptr;
const void* g_mission_slot = nullptr;
HandleBlows g_original = nullptr;

template <typename T>
T field(const void* object, size_t offset) {
    T value;
    memcpy(&value, static_cast<const char*>(object) + offset, sizeof value);
    return value;
}

bool is_player(const void* agent) {
    const uint32_t address = field<uint32_t>(g_mission_slot, 0);
    if (address == 0) return false;  // no mission is running
    const void* mission = reinterpret_cast<const void*>(static_cast<uintptr_t>(address));
    const int32_t player = field<int32_t>(mission, kMissionPlayer);
    return player >= 0 && field<int32_t>(agent, kAgentId) == player;
}

void replacement_blows(void* agent, float seconds) {
    if (agent == nullptr || !is_player(agent)) {  // most calls end here
        g_original(agent, seconds);
        return;
    }
    const float before = field<float>(agent, kAgentHealth);
    g_original(agent, seconds);
    const float damage = before - field<float>(agent, kAgentHealth);
    if (damage <= 0.0f) return;
    const mf_template_value_v1 values[] = {MF_INT("damage", static_cast<int32_t>(damage + 0.5f))};
    char* text = g_api->render_template(g_context, "player took {{ damage }}", values, MF_COUNT(values));
    if (text != nullptr) g_api->log(g_context, MF_LOG_INFO, text);
    free(text);
}
}  // namespace

MF_MOD_START(damage_log)(const mf_api_v1* api, const mf_mod_context_v1* context) {
    if (api == nullptr || context == nullptr || api->abi_version != MF_NATIVE_ABI_VERSION ||
        !MF_API_HAS(api, render_template)) return MF_ERROR_INVALID_ARGUMENT;
    g_api = api;
    g_context = context;

    // 1. Resolve everything the mod needs before hooking anything.
    g_mission_slot = api->resolve_game_address(context, kGame, 0x7b9440, 4, MF_MEMORY_READ);
    if (g_mission_slot == nullptr) {
        api->log(context, MF_LOG_ERROR, "inactive: cannot find the current mission");
        return MF_ERROR_NOT_FOUND;
    }

    // 2. Install the hook.
    mf_function_hook_v1 blows{};
    blows.struct_size = sizeof(blows);
    blows.behavior = MF_HOOK_CHAIN;
    blows.hook_id = "blows";
    blows.target_library = kGame;
    blows.offset = 0x97dec;
    blows.replacement = reinterpret_cast<void*>(&replacement_blows);
    blows.original = reinterpret_cast<void**>(&g_original);
    const mf_result_v1 result = api->hook_function(context, &blows);
    api->log(context, result == MF_OK ? MF_LOG_INFO : MF_LOG_ERROR,
             result == MF_OK ? "active" : "inactive: cannot hook blows");
    return result;
}
```

When the mod grows:

- **Required parts:** return an error from `mod_start` only if the mod cannot work at
  all. The launcher then turns the mod off and restarts the game without it.
- **Optional parts:** if an address, a hook or another mod is missing, log it once, leave
  that feature off and return `MF_OK`. Hooks that are already installed keep running, so
  they must work without the missing part.
- **Lists of agents, items or props:** read the count, keep every index below it, and
  check each pointer before using it, because slots can be empty.
- **Items, particles and scenes:** find them by name. Their numeric ids differ between
  game modules.

### If the mod changes rules or physics

- **Time:** use the time step passed to the tick. Zero means the game is paused. Cap long
  steps (Fire Damage uses 0.25 s), so a freeze does not apply several seconds at once.
- **Rate:** add up the time and apply the effect at a fixed interval. A fixed amount per
  frame would be stronger at a higher frame rate.
- **Scene changes:** remember which mission and scene the stored state belongs to, and
  reset it when either changes. Check again after calling the original, because a script
  can end the mission during that call.
- **Multiplayer:** change health or movement only in single player and on the host, which
  sends the result to clients. The 32-bit value at `0x7b8fdc` in the supported game build
  is 1 on a client.
- **Applying damage:** use the game's own damage function. Writing health directly skips
  difficulty, mission triggers, messages and network events.

### If the mod draws or edits shaders

To edit a shader, hook `glShaderSource` with `hook_import` and run the text through
`edit_text`. This edit gives every shader that contains the line a warmer colour:

```cpp
constexpr mf_text_edit_v1 kEdits[] = {
    // {{ colour }} captures whatever the game assigns here, and the new line reuses it.
    {MF_EDIT_REPLACE, "gl_FragColor = {{ colour }};",
     "gl_FragColor = ({{ colour }}) * vec4 (1.0, 0.95, 0.85, 1.0);"},
};
char* edited = api->edit_text(context, source, kEdits, MF_COUNT(kEdits), nullptr, 0);
// NULL: the line is missing or appears more than once. Pass the original text on.
```

To change only one kind of shader, add an `MF_EDIT_REQUIRE` edit with a line that only
that shader contains.

The README's [Templates and text edits](../../README.md#templates-and-text-edits) section lists
all edit operations. Its **Game shaders** part explains how to pass the edited text to
OpenGL and when to free it.

To draw new things:

- Collect positions in a function that runs once per frame on the game thread, and draw in
  one that runs on the render thread. The render thread must not read agents or props
  itself, because the game may be changing them at that moment.
- Pass finished data between the threads. For content built once per scene, exchange a
  single pointer. `Content` stands for the mod's own structure:

  ```cpp
  Content* g_next = nullptr;  // finished, waiting for the render thread

  // Game thread: publish new content. Free the previous one if it was never taken.
  Content* unused = __atomic_exchange_n(&g_next, content, __ATOMIC_ACQ_REL);
  free(unused);

  // Render thread: take new content, if any. It now belongs to this thread.
  Content* next = __atomic_exchange_n(&g_next, static_cast<Content*>(nullptr), __ATOMIC_ACQ_REL);
  ```

  For positions that change every frame, rotate between a few fixed buffers,
  so the game thread never writes the one being drawn.
- Create OpenGL objects on the render thread, at the first draw. Create them again if
  `eglGetCurrentContext` returns a different context, because the old ones are gone.
- Save every OpenGL state the mod changes and restore it after drawing: program, vertex
  array, buffers, textures, blending, depth, culling and colour mask. Otherwise the game's
  own objects can be drawn wrong.
- Limit how many objects are drawn and how much memory they use. Skip the farthest ones
  first.
- To attach something to a game model, read its size and shape from the model file with a
  small script that writes a header. Guessed positions leave objects floating or buried.

For example, a mod that decorates towns for winter can scan the scene once when it loads,
prepare the decorations on the game thread, and draw them after the game's main pass. A
simple overlay needs only an `eglSwapBuffers` hook, like the one in the
[demo mod](../../demo-mod/mod.cpp).

### Check the mod

1. Build with `ANDROID_ABI=both`. If the build is rejected, look up the reason code it
   prints in the README's tables for [game addresses](../../README.md#game-addresses) and
   [game calls](../../README.md#calling-game-functions).
2. Import the output folder in the launcher, enable the mod and restart the game. Read the
   log with `adb logcat -s ModFramework`, or ask the user for it, and find the lines that
   start with the mod's id.
3. Use the feature, then repeat it after changing scenes, pausing, dying, loading a save
   and switching to another game module. Compare with the mod turned off.
4. Tell the user what was built, what was seen working in the game and what is still
   untested.

| Symptom | Check first |
| --- | --- |
| No log line from the mod | Is it enabled, was the game restarted, and does the package contain the object for this launcher's ABI? |
| The game restarts and the mod is off | `mod_start` returned an error. The log names the mod and the result. |
| The launcher refuses to start the mod | Is `gameBuilds` declared? Offsets and patches need it. |
| `MF_ERROR_INVALID_ARGUMENT` | Do the hook's id, behavior, library and offset match the manifest exactly? Is `struct_size` set? |
| `MF_ERROR_DENIED` | Did the player switch the hook off? Is the offset the first instruction of a function? |
| `MF_ERROR_NOT_FOUND` | Is the library name right, and the symbol in its mangled form? |
| `MF_ERROR_CONFLICT` | Which mod in `PRESHIPPED_HOOKS.txt` hooks the same target, and can this one use `CHAIN`? |
| `MF_ERROR_PATCH_MISMATCH` | Were the bytes read from the same game build? Does another mod patch them? |
| "active", but nothing happens | Log once from the replacement. If that line never appears, the game does not call this function here: check the callers again. |
| Wrong values, or a crash on the first call | Compare the function's signature with the assembly: number of arguments, `float` or `int`, and the hidden first pointer used to return a structure. |
| Works on ARMv7, crashes on ARM64 | Look for a native pointer stored in a `uint32_t`, a `void**` read from game memory, or `long` in a game structure. |
| Crashes after a scene change | Look for a pointer kept from the previous mission or scene. |
