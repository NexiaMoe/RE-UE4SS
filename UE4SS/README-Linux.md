# Linux Dedicated Server Support

Linux currently builds an injected `UE4SS` shared library for the Palworld
dedicated server. It includes runtime discovery, ProcessEvent hooks, and a
versioned native Linux mod API. The full Windows `CppUserModBase` and Lua APIs
are not yet available on Linux.

## Build

```sh
cmake -S . -B build/linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build/linux
```

The build produces:

- `build/linux/UE4SS/libUE4SS.so`
- `build/linux/UE4SS/UE4SSSymbolDump`

Preload `libUE4SS.so` when launching `PalServer-Linux-Shipping`. The library
checks the executable name and remains idle in other processes.

To create an installation tree, run:

```sh
cmake --install build/linux --prefix /path/to/Pal/Binaries/Linux
```

## Native Mods

Native Linux mods use this layout:

```text
Mods/<ModName>/dlls/main.so
```

Enable a mod with `Mods/<ModName>/enabled.txt` or an entry such as
`<ModName> : 1` in `Mods/mods.txt`. A mod exports `ue4ss_mod_init_v2` and uses
the C-compatible SDK installed at `SDK/include/UE4SS/Mod/LinuxModApi.h`.

The generic API currently provides:

- Logging
- Serial-validated loaded UObject handles
- Object lookup by short name, outer, and class
- Object name, class, and outer access
- Exact-owner UFunction lookup and synchronous ProcessEvent invocation
- Pre/post notifications for intercepted ProcessEvent calls
- FIFO deferred callbacks at the next outermost intercepted dispatch
- Versioned game-extension discovery

Palworld-specific chat and gameplay services are exposed separately through
`SDK/include/UE4SS/Server/Palworld/ModApi.h` under the `ue4ss.palworld`
extension ID.

Modules are loaded with `RTLD_LOCAL`. Put dependent libraries beside `main.so`
and link the mod with an `$ORIGIN` RUNPATH. ProcessEvent callbacks run
synchronously on the calling hook thread. Deferred callbacks run when the next
outermost supported ProcessEvent is intercepted; neither mechanism currently
guarantees Unreal game-thread affinity. No C++ exception may cross the API
boundary.

## Limitations

- Runtime layouts and anchor addresses target the currently tested Palworld
  Linux server build and must be rediscovered after incompatible game updates.
- The host checks the executable GNU build ID and file size before touching
  build-specific memory. Unknown server builds are logged and left unmodified.
- The Linux API v2 is a dedicated-server C ABI, not yet the Windows-compatible
  `CppUserModBase` API.
- ProcessEvent notifications currently cover `APalPlayerController` and
  `APalPlayerState`, not every UObject in the process.
- Lua mods are not yet supported.
- The Windows target and dependency graph remain unchanged.
