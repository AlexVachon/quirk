# Installing Quirk

Quirk is a self-hosted language compiler built on LLVM 14. It produces native binaries via JIT (default) or AOT (`-o <file>`).

---

## Debian / Ubuntu: the .deb (recommended)

From 7.100.0 every release has a `.deb`; apt installs the libraries it
needs (LLVM 14, the Boehm GC, OpenSSL, and the tools for `quirk -o`) with
it. Ubuntu 22.04 / 24.04, Debian 12, WSL's Ubuntu:

```bash
curl -fLO https://github.com/AlexVachon/quirk/releases/download/v7.100.0/quirk_7.100.0_amd64.deb
sudo apt install ./quirk_7.100.0_amd64.deb
quirk --version
```

(Any version: the `.deb` is with each release's files on
[Releases](https://github.com/AlexVachon/quirk/releases).) It goes in
`/usr/lib/quirk`, with `quirk` in `/usr/bin`: nothing to add to your shell
profile. To update, do the same with the newer `.deb` (`quirk compiler
update` prints the two commands); to remove, `sudo apt remove quirk`. For
`use window` / `use ui` also `sudo apt install libsdl2-2.0-0`.

On **Ubuntu 20.04**, add the LLVM apt repository first (see
[Requirements](#prebuilt-install)): its archive has no LLVM 14.

**Coming from the one-liner install?** Remove the old copy so it doesn't
shadow this one: `rm -rf ~/.quirk/bin ~/.quirk/packages`, and delete the
`QUIRK_HOME` / `PATH` lines it had you add to your shell profile.

---

## One-liner install (prebuilt binary, Linux x86_64)

```bash
curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh
```

Drops the compiler + runtime + stdlib into `~/.quirk/`. After it runs, add the two `export` lines it prints to your shell profile.

**Install the system libraries first.** The prebuilt binaries use the
system's LLVM 14, Boehm GC and OpenSSL (they aren't bundled); see
[Requirements → Prebuilt install](#prebuilt-install). The installer checks
for them and lists any that are missing.

To install a specific version:

```bash
curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh -s -- --version=v7.98.0
```

To also install the **VSCode extension** in one go (requires the `code` CLI on PATH):

```bash
curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh -s -- --with-extension
```

For VSCodium / Cursor / Theia, point at the right CLI:

```bash
curl -fsSL https://raw.githubusercontent.com/AlexVachon/quirk/main/install.sh | sh -s -- --with-extension --code-cmd=codium
```

If you don't pass `--with-extension`, the installer just prints the link to grab the `.vsix` manually. `--install-extension` still works as a legacy alias.

Other platforms (macOS, ARM): build from source — see below. **Windows:**
a native build (experimental) — see [Windows (native)](#windows-native) —
or WSL, see [Windows (WSL)](#windows-wsl).

---

## What's in the install

The install gives you two artifacts in `bin/`:

| File | Role |
|------|------|
| `quirk` | The compiler / package manager CLI |
| `runtime.so` | C runtime (GC, stdlib externs, OS bridges) |

Both are needed at run time. `quirk` resolves `runtime.so` from its own directory, so as long as they ship together, you can place them anywhere.

---

## Requirements

### Prebuilt install

What `quirk` and `runtime.so` load when they start, plus what's needed for
the optional features:

| Needed for | Library / tool | Debian / Ubuntu package |
|------------|----------------|-------------------------|
| running anything | LLVM 14 (`libLLVM-14.so.1`) | `libllvm14` (Ubuntu 24.04: `libllvm14t64`) |
| running anything | Boehm GC (`libgc.so.1`) | `libgc1` (Ubuntu 20.04: `libgc1c2`) |
| hashes, secure random, TLS (`crypto`, `https://`) | OpenSSL 3 or 1.1 (`libssl.so.3` / `.so.1.1`) | `libssl3` (Ubuntu 24.04: `libssl3t64`; Ubuntu 20.04: `libssl1.1`) |
| `quirk -o`, `quirk bundle`, the build cache | `llc-14`, `gcc`, the GC's link library | `llvm-14 gcc libgc-dev` |
| `use window` / `use ui` | SDL2 (`libSDL2-2.0.so.0`) | `libsdl2-2.0-0` |
| `quirk install` from git | git | `git` |

**Ubuntu 24.04** (WSL's default Ubuntu):

```bash
sudo apt-get install -y libllvm14t64 libgc1 libssl3t64 llvm-14 gcc libgc-dev libsdl2-2.0-0
```

**Ubuntu 22.04, Debian 12:**

```bash
sudo apt-get install -y libllvm14 libgc1 libssl3 llvm-14 gcc libgc-dev libsdl2-2.0-0
```

**Ubuntu 20.04**: LLVM 14 isn't in the default archive; add the LLVM apt
repository first:

```bash
curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | sudo gpg --dearmor -o /usr/share/keyrings/llvm-archive-keyring.gpg
echo "deb [signed-by=/usr/share/keyrings/llvm-archive-keyring.gpg] https://apt.llvm.org/focal/ llvm-toolchain-focal-14 main" \
    | sudo tee /etc/apt/sources.list.d/llvm-14.list
sudo apt-get update
sudo apt-get install -y libllvm14 libgc1c2 libssl1.1 llvm-14 gcc libgc-dev libsdl2-2.0-0
```

OpenSSL is loaded when first used, so a program that doesn't hash, make
random tokens or speak TLS runs without it; the first call that needs it
says what to install. (Before 7.99.0 `runtime.so` needed OpenSSL 1.1
exactly, and didn't load on Ubuntu 22.04+ / Debian 12+.) Distros without
an LLVM 14 package (Debian 13, Ubuntu 25.04+): build from source against
LLVM 14 from apt.llvm.org.

To see what's missing on a machine: `ldd ~/.quirk/bin/quirk ~/.quirk/bin/runtime.so | grep "not found"`.

### Source build

| Dependency | Why | Debian / Ubuntu package |
|------------|-----|-------------------------|
| LLVM 14 | Code generation + JIT, `llc` for `-o` | `llvm-14 llvm-14-dev libllvm14` |
| Boehm GC | Runtime memory management | `libgc-dev` |
| OpenSSL | TLS (`net`), `crypto.*` hashes / HMAC / UUID | `libssl-dev` |
| build tools | C++17 compile, fetching the stdlib | `build-essential pkg-config git curl` |

On Ubuntu 20.04, add the LLVM apt repository first (see above).

**macOS:** builds cleanly from source as of v1.3.0 (POSIX-clean code +
`_NSGetExecutablePath` for the exe-path lookup). Prebuilt tarballs not
yet published — GitHub Actions needs a macOS job before the release
workflow can produce them. To build:

```bash
brew install llvm@14 bdw-gc openssl@3
git clone https://github.com/AlexVachon/quirk.git
cd quirk/quirk-compiler
make bootstrap-stdlib                                           # fetch the stdlib repos
LLVM_CONFIG=$(brew --prefix llvm@14)/bin/llvm-config make -j$(sysctl -n hw.ncpu)
export QUIRK_HOME="$(pwd)"
export PATH="$QUIRK_HOME/bin:$PATH"
```

**Windows:** see [Windows (native)](#windows-native) or
[Windows (WSL)](#windows-wsl).

---

## Windows (native)

**Experimental**, from 7.25.0 (Windows 10 1803+ / Windows 11, x86_64).
In PowerShell:

```powershell
irm https://raw.githubusercontent.com/AlexVachon/quirk/main/install.ps1 | iex
```

It installs into `%USERPROFILE%\.quirk` and adds `%USERPROFILE%\.quirk\bin`
to your user PATH. Open a new terminal, then `quirk --version`. With
options, download the script first:

```powershell
irm https://raw.githubusercontent.com/AlexVachon/quirk/main/install.ps1 -OutFile install.ps1
.\install.ps1 -Dir C:\tools\quirk -NoModifyPath -WithExtension
```

What works: running programs (the JIT), the REPL, the stdlib, the package
manager, `quirk test`, venvs (`.venv\bin\activate.bat` in cmd,
`. .venv\bin\Activate.ps1` in PowerShell), `window` / `ui`, and
`quirk compiler update`.

Building executables (`quirk -o app.exe`, and the background build cache
that makes repeated runs start faster) needs a linker plus the Windows SDK
libraries: install **Visual Studio Build Tools** ("Desktop development
with C++") and run quirk from a *Developer PowerShell*, or put LLVM's
`lld-link` on PATH. Without one, programs still run, through the JIT. An
`.exe` built with `-o` finds `runtime.dll` through PATH, so keep quirk's
`bin` on PATH (or copy the DLLs from it next to the `.exe`).

Status, the build-from-source steps and what's left:
[docs/WINDOWS-PORT.md](quirk-compiler/docs/WINDOWS-PORT.md). If something
doesn't work natively, WSL (below) is the fully supported route.

---

## Windows (WSL)

Quirk runs on Windows through **WSL** (Windows Subsystem for Linux), with
everything working: the compiler, the stdlib, the VS Code extension, and
`window` / `ui` windows (shown on your desktop by WSLg).

1. **Install WSL** (Windows 10 2004+ / Windows 11). In PowerShell as
   administrator:
   ```powershell
   wsl --install -d Ubuntu
   ```
   Restart when asked, then open **Ubuntu** from the Start menu and pick a
   user name and password.
2. **Install Quirk inside Ubuntu** with the `.deb`, as in
   [Debian / Ubuntu](#debian--ubuntu-the-deb-recommended), plus
   `sudo apt install libsdl2-2.0-0` for `use window` / `use ui`. (Or the
   one-liner below, after the libraries in
   [Requirements → Prebuilt install](#prebuilt-install).)
3. **VS Code:** install VS Code on Windows, then the **WSL** extension
   (`ms-vscode-remote.remote-wsl`). In the Ubuntu terminal, `cd` to your
   project and run `code .` — VS Code opens connected to WSL. Install the
   Quirk extension *in WSL* (the `.vsix` from
   [Releases](https://github.com/AlexVachon/quirk/releases):
   Extensions → `…` → **Install from VSIX…**). Cursor and VSCodium users
   can install **Quirk** from Open VSX.

Tips: keep projects inside the Linux file system (`~/code/...`, not
`/mnt/c/...`) — it's much faster; `explorer.exe .` opens the current
folder in Windows Explorer.

---

## Quick install (Ubuntu / Debian / WSL)

```bash
git clone https://github.com/AlexVachon/quirk.git
cd quirk/quirk-compiler
bash setup.sh
```

> Since 2.0.2 the stdlib is **not** committed to the compiler repo. Its
> packages live in their own `github.com/AlexVachon/quirk-<name>`
> repos and are cloned in by `make bootstrap-stdlib` (`setup.sh` runs it). The release tarball
> (`install.sh` users) bundles them automatically — only source-build
> contributors need this step.

`setup.sh` does four things:

1. `apt install` the system dependencies (on Ubuntu 20.04, add the LLVM
   apt repository first: see [Requirements](#requirements)).
2. Fetch the stdlib and build the compiler + runtime via `make`.
3. Append `export QUIRK_HOME=<repo>/quirk-compiler` and `PATH` to your shell rc.
4. Smoke-test `bin/quirk --help` and verify `bin/runtime.so` is in place.

When it finishes:

```bash
source ~/.bashrc           # or ~/.zshrc
quirk --version
```

---

## Manual install

If you'd rather drive the build yourself:

```bash
# 1. System packages (Ubuntu 20.04: add the LLVM apt repository first)
sudo apt-get install -y build-essential pkg-config git curl \
    libgc-dev libssl-dev \
    llvm-14 llvm-14-dev libllvm14

# 2. Fetch the stdlib + build
cd quirk-compiler
make bootstrap-stdlib
make -j2                     # more jobs build faster but need more RAM

# 3. Verify
export QUIRK_HOME="$PWD"
./bin/quirk --version
echo 'define main() { print("Hello, Quirk!") }' > /tmp/hi.quirk
./bin/quirk /tmp/hi.quirk
# Hello, Quirk!
```

The compiler + runtime end up in `quirk-compiler/bin/`.

### Putting `quirk` on PATH

Two options. Pick whichever fits your workflow.

**Option A — point PATH at the build tree (dev style):**

```bash
echo 'export QUIRK_HOME="'"$PWD"'"' >> ~/.bashrc
echo 'export PATH="$QUIRK_HOME/bin:$PATH"' >> ~/.bashrc
source ~/.bashrc
```

`QUIRK_HOME` is how the runtime finds the standard library (`$QUIRK_HOME/packages/`).
Pre-1.0.8 installs used `$QUIRK_HOME/libs/`; the resolver still accepts that
name so existing trees keep working until you reinstall.

**Option B — install to `/usr/local` (system-wide):**

```bash
sudo install -m 755 bin/quirk     /usr/local/bin/
sudo install -m 755 bin/runtime.so /usr/local/bin/

sudo mkdir -p /usr/local/lib/quirk
sudo cp -r packages/* /usr/local/lib/quirk/
```

No `QUIRK_HOME` needed in this case — Quirk falls back to `/usr/local/lib/quirk/` when the env var is unset.

---

## Verifying

```bash
quirk --version
quirk --help                             # full command reference
echo 'define main() { print("ok") }' | tee /tmp/x.quirk
quirk /tmp/x.quirk                          # ok
```

If you see `Error: could not load runtime.so`, the `quirk` binary couldn't find `runtime.so` next to itself. Make sure they're in the same directory (or that `$QUIRK_HOME/bin/runtime.so` exists).

---

## Troubleshooting

| Symptom | Likely cause | Fix |
|---------|--------------|-----|
| `error while loading shared libraries: libLLVM-14.so.1` | LLVM 14 not installed | `apt install libllvm14` (Ubuntu 20.04: from apt.llvm.org, see [Requirements](#requirements)) |
| `could not load runtime.so` … `libgc.so.1` | Boehm GC not installed | `apt install libgc1` (20.04: `libgc1c2`) |
| `RuntimeError: OpenSSL not found` | OpenSSL not installed | `apt install libssl3` (24.04: `libssl3t64`; 20.04: `libssl1.1`) |
| `could not load runtime.so` … `libssl.so.1.1` | a release before 7.99.0 on Ubuntu 22.04+ / Debian 12+ | install 7.99.0 or later |
| `llvm-config-14: not found` (source build) | LLVM 14 dev tools missing, or elsewhere | `apt install llvm-14 llvm-14-dev`; or `make LLVM_CONFIG=/path/to/llvm-config` |
| `gc.h: No such file` / `-lgc` not found | libgc-dev missing | `apt install libgc-dev` |
| `quirk -o` fails: `llc-14: not found` / `gcc: not found` | AOT tools missing | `apt install llvm-14 gcc libgc-dev` |
| `Could not open module 'typing'` | Compiler can't find stdlib | Verify `$QUIRK_HOME` is set (`echo $QUIRK_HOME`) or that you run from a directory next to a `packages/` (or legacy `libs/`) |
| `openssl/ssl.h: No such file` / `Crypto_*` symbols missing | OpenSSL dev files missing | `apt install libssl-dev` then rebuild |

---

## Updating

Prebuilt install: `quirk compiler update`, or run the installer again.
Source build:

```bash
cd quirk-compiler
git pull
make bootstrap-stdlib
make -j2
```

The CLI is forward-compatible — venvs and `packages/` directories from earlier versions keep working without reinstall.

---

Next: [PACKAGES.md](PACKAGES.md) for using and creating Quirk packages.
