# minipkg

A lightweight, fast `.deb` package manager written in C, powered by **libsolv** for dependency resolution and **libcurl** for parallel downloads.

## Features

- **Fast Dependency Resolution:** Uses `libsolv` (the same solver engine behind `dnf` and `zypper`) to resolve dependencies, upgrades, and removals cleanly.
- **Parallel Downloads:** Fetches repository metadata (`Packages.xz` / `Packages.gz`) and `.deb` packages concurrently using `libcurl` multi-handle transfers.
- **APT Source Compatibility:** Reads standard APT repository definitions out of the box—supporting both traditional one-line `.list` files and modern deb822 `.sources` stanzas, as well as flat repositories.
- **Checksum Verification:** Verifies downloaded `.deb` archives against repository checksums via `libsolv` before installation.
- **Minimal Overhead:** Single-file C implementation that delegates low-level package unpacking and configuration directly to `dpkg`.

## Dependencies

To build `minipkg`, you need a C99/C11 compiler and the development headers for `libcurl` and `libsolv`:

- `gcc` or `clang`
- `libcurl` (`libcurl4-openssl-dev` or `libcurl4-gnutls-dev`)
- `libsolv` (`libsolv-dev` and `libsolvext-dev`)
- `dpkg` (runtime)

On Debian/Ubuntu-based systems:

```bash
sudo apt install build-essential libcurl4-openssl-dev libsolv-dev libsolvext-dev

Building

Compile directly with gcc:
Bash

gcc -O2 -Wall -Wextra minipkg.c -o minipkg $(pkg-config --cflags --libs libcurl libsolv libsolvext)

(If pkg-config files are not available for libsolv, pass -lcurl -lsolv -lsolvext directly.)

Optionally install it system-wide:
Bash

sudo install -m 0755 minipkg /usr/local/bin/minipkg

Usage
Plaintext

minipkg [-y] [-j N] <command> [arguments]

Commands
Command	Description
refresh	Download and update repository package lists in parallel (Packages.xz with .gz fallback). (Replaces apt update)
search <pattern>	Search available and installed packages by name or summary (case-insensitive).
install <pkg..>	Resolve dependencies, download .deb files in parallel, verify checksums, and install via dpkg -i.
remove <pkg..>	Remove installed packages while keeping configuration files (dpkg --remove).
purge <pkg..>	Remove installed packages along with their configuration files (dpkg --purge).
upgrade	Upgrade all installed packages to their latest available versions.
Options

    -y — Assume "yes" to confirmation prompts and run non-interactively.

    -j N — Set the maximum number of parallel downloads (default: 8).

    -h — Display help and exit.

Examples
Bash

# Refresh repository indexes using 12 parallel connections
sudo minipkg -j 12 refresh

# Search for a package (does not require root)
minipkg search neovim

# Install packages without confirmation prompt
sudo minipkg -y install curl git htop

# Upgrade the entire system
sudo minipkg upgrade

# Remove a package and its configuration files
sudo minipkg purge htop

Configuration & Environment

By default, minipkg reads repository sources from:

    /etc/minipkg/sources.list

    /etc/apt/sources.list

    /etc/apt/sources.list.d/*.list and *.sources

You can override default paths and behavior using environment variables:
Variable	Default	Description
MINIPKG_SOURCES	(APT + minipkg paths)	Path to a custom sources file or directory. When set, default paths are ignored.
MINIPKG_LISTS	/var/lib/minipkg/lists	Directory where downloaded Packages lists are stored.
MINIPKG_CACHE	/var/cache/minipkg/archives	Cache directory for downloaded .deb files.
MINIPKG_NOROOT	(unset)	Set to any value to bypass the root privilege check (useful for testing in rootless/custom environments).
Limitations

    No Release/GPG Signature Verification: minipkg verifies package checksums (SHA256, etc.) listed in Packages indexes, but does not yet verify GPG signatures on Release / InRelease files. Use trusted repositories over HTTPS.

    No apt-mark / Autoremove Tracking: Installed packages are handed directly to dpkg, so manual vs. automatic installation states are not tracked separately.


<ElicitationsGroup message="İstersen bir sonraki adımda şunları da hazırlayabiliriz:">
  <Elicitation label="GitHub projesi için Makefile ve LICENSE dosyası oluştur" query="minipkg projesi için install ve clean hedefleri olan profesyonel bir Makefile hazırla"/>
  <Elicitation label="Release/InRelease GPG imza doğrulaması ekle" query="minipkg C koduna repository Release dosyaları için GPG imza doğrulaması nasıl eklenir göster"/>
</ElicitationsGroup>
