# Proton Inject

DLL injector for Proton games, built with C++ and Qt 6.


<img width="630" height="743" alt="Screenshot_20260809_220312" src="https://github.com/user-attachments/assets/22da1829-7703-424f-8c3a-c8bde8715bf9" />

## Requirements
- Steam and Proton for Steam games
- [umu-run](https://github.com/Open-Wine-Components/umu-launcher) for non-Steam games

## Installation & Download
[Download](https://github.com/Jilwer/Proton-Inject/releases/latest) the latest release or build from source. Not packaged for distro repos.

The binary is portable and installation is **not** required, but it can install itself for a menu entry:

```bash
./proton-inject --install
```

It copies itself to `~/.local/bin`, installs its icons, and writes
`~/.local/share/applications/proton-inject.desktop`. Everything lands under `$HOME`, so no root
is involved. To reverse it:

```bash
proton-inject --uninstall
```

Profiles and settings are left in place.



## Architecture & Features

- C++ Qt 6 Widgets GUI that follows the system theme, with a shared CLI injection core
- MinGW injector and loader embedded in the Linux binary
- Both Steam and non-Steam games attach to an already-running game process; launch the game first, then inject
- Steam games: the injector runs inside the game's Proton prefix via `proton runinprefix`
- Non-Steam games: the injector runs in the same prefix via `umu-run` 
- `liatll` and `liatmm` skip the prefix entirely and inject from Linux by pid, so they need no
  AppID, prefix or Proton build; the GUI hides the whole Game group when either is selected
- Optional loader DLL with a mods folder under the prefix Documents directory
- Mods added and removed from the Loader tab
- Profiles for saving AppIDs and settings
- Portable single binary that can install itself with a desktop entry

## Injection Methods

| Method | Function | Stealth | Compatibility |
|--------|----------|---------|---------------|
| `crt` | CreateRemoteThread | Low | Highest |
| `apc` | QueueUserAPC | Medium | High |
| `nt` | NtCreateThreadEx | High | High |
| `liatll` | Linux IAT hook + LoadLibrary (`/proc/pid/mem`) | Highest | Needs same-uid mem access; 64-bit Proton only |
| `liatmm` | Linux IAT hook + manual map (`/proc/pid/mem`) | Highest | Needs same-uid mem access; 64-bit Proton only |



## F.A.Q
### Which injection method should I use?
Start with `crt`. It has the best Proton/Wine compatibility. See the table above for a quick comparison.

`apc` and `nt` run a Windows injector inside the prefix. `liatll` (Linux IAT + LoadLibrary) and
`liatmm` (Linux IAT + manual map) hook a game import from Linux via `/proc/pid/mem` and do not
launch `injector.exe`. `liatmm` maps the DLL into the process without registering it with the
Windows loader, so it does not appear in the module list. Both need classic same-uid access to
the game process (`kernel.yama.ptrace_scope=0` on many distros); if that fails, use `crt`.

### Where are mods stored?
`<Proton Prefix>/drive_c/users/steamuser/Documents/proton-inject-mods`

The Loader tab's **Add…** copies DLLs in there and **Remove** deletes them, creating the folder on
the first mod if the loader has not run yet.

### Where does proton-inject keep its own files?
| Path | Contents |
| --- | --- |
| `~/.config/proton-inject/` | `config.json` and `profiles/` |
| `~/.proton-inject/pfx` | default Wine prefix for non-Steam games |
| `~/.proton-inject/history.json` | recent injections shown in the GUI |

Versions up to 1.3.2 used `~/.proton-injector` for the last two. It is moved automatically on
first run of 1.3.3, and saved prefixes pointing at the old name are redirected.

### Do I need to install it?
No. It is fully portable, just run the binary. `--install` is there if you want it in your
application menu.

## Building

Requirements:

- CMake 3.25+ and Ninja
- C++23 compiler (GCC 13+ or Clang 17+)
- Qt 6 Widgets (`qt6-base-dev` on Debian/Ubuntu)
- MinGW-w64 (`x86_64-w64-mingw32-g++`) and `objcopy`

```bash
cmake --preset release
cmake --build --preset release -j"$(nproc)"
```

Output: `build/proton-inject`

Optional: `just build`, `just release`, `just run`

## Third-party

Vendored under `third_party/`:

- [CLI11](https://github.com/CLIUtils/CLI11) 2.7.2 (BSD-3-Clause) for CLI argument parsing
- [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 (MIT) for profile config serialization

## Thanks
- [proton-injector](https://github.com/jokelbaf/proton-injector) (MIT) for reference material on apc and nt injection methods

## Contributing
Feel free to submit pull requests at will, given the time I will review them and merge them when the time becomes available

## AI Contributions
This codebase is NOT anti-llm, however, please do not submit any monolithic AI generated pull requests that are unreasonable to review as they will be ignored.
Treat any committed code as your own, review it, and make sure you have an understanding of its functionality before submitting any pull requests.

## License

This code is licensed under the GNU GPL v3. Please see the [LICENSE](LICENSE) file for more details.
