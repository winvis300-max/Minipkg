# minipkg

A small package manager for Now Linux.

## Build (on Fedora)

```sh
sudo dnf install python3 python3-solv rpm make binutils patchelf
make
sudo make install                              # /usr/local/bin/minipkg
sudo make install DESTDIR=$LFS PREFIX=/usr     # or into an LFS partition
```

The result is `dist/minipkg`, a single file containing Python, libsolv, the rpm tools and glibc
(wrapped with `staticx`). `make clean` removes all build files. The first build needs internet access.

## Requirements on the target system

- `/proc` mounted and an executable `/tmp`
- `/bin/sh` and whatever tools package scripts call
- Repository files (`*.repo`) and GPG keys, which are not bundled
- `--releasever` if `/etc/os-release` does not carry a Fedora version

```sh
# run on Fedora ($LFS = mounted LFS partition)
sudo mkdir -p $LFS/etc/yum.repos.d $LFS/etc/pki
sudo cp /etc/yum.repos.d/*.repo $LFS/etc/yum.repos.d/
sudo cp -r /etc/pki/rpm-gpg $LFS/etc/pki/
```

## Usage

```sh
minipkg update                 # download repository metadata
minipkg search htop
minipkg install htop
minipkg remove htop            # also removes packages that depend on it
minipkg upgrade
minipkg list
minipkg --version
```

`update`, `install`, `remove` and `upgrade` need root when working on `/`.

| Option | Meaning | Default |
|---|---|---|
| `--root DIR` | install root | `/` |
| `--repodir DIR` | directory with `.repo` files | `/etc/yum.repos.d` |
| `--cache DIR` | cache directory | `/var/cache/minipkg` |
| `--releasever N` | value of `$releasever` | from `os-release` |
| `-y` | do not ask for confirmation | off |

Options go before the command: `minipkg --releasever 44 update`.

## Limitations and warnings

- Installing Fedora packages on LFS can overwrite glibc and other core files and break the system.
  Back up first and try `--root /tmp/test`.
- Do not use `upgrade` as a full system upgrade: multiple kernel versions are not handled.
- No module streams, transaction history or rollback.
- Supports `baseurl` and `metalink`, not `mirrorlist`.
