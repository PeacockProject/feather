# feather

`ftr` — the PeacockOS package manager.

PeacockOS is the **base layer** and owns the root filesystem. feather installs
and manages the base-layer packages: `layout = "system"` packages land in the
base rootfs (`/`), `layout = "app"` packages under `/apps/<name>`, and
`layout = "compat"` shims under `/compat/<runtime>`. Per-app state lives under
`/data`. `layout = "meta"` packages carry only dependencies and hooks.
`layout = "peacock"` was retired when the base became the root filesystem;
platform packages now use `layout = "system"` and install at their final path.

A conventional distro (Arch, Debian, Alpine, Fedora, Void, Kali, openSUSE, ...)
is installed as a *flavor* under `/flavors/<flavor>` and entered as a namespaced
guest by `peacock-init`. The flavor's own package manager owns the distro
userland inside that tree. feather can lay down a prebuilt flavor rootfs with
`ftr install --root /flavors/<flavor> flavor-<name>-base` (the
`pack-flavor-base.sh` / assemble flow), but it does not replace the flavor's
package manager. The on-device installer uses the flavor's signed
`install.toml` blueprint to fetch and extract that rootfs instead.

This repo is the C source for the `ftr` binary. Release builds are static
against musl (the `peacock-ports` port uses `zig cc -target ...-linux-musl`),
so `ftr` runs on the base, in PRP, and inside a flavor's chroot without a libc
dependency. `make install` defaults to `/usr/bin/ftr`; the
`peacock-ports` feather port installs it there in the base rootfs.

## How it fits in

```
   peacock-ports/           manifest source
       │
       ▼
   Peacock CLI              builds .feather archives (build-packages) and
       │                    flavor-<name>-base rootfs (bootstrap-flavor)
       ▼
   build farm / genmirror   signs archives + index, publishes channels
       │
       ▼
   ftr (this binary)        on-device install / upgrade / remove
       │
       ├─ /                  system layout: kernel, firmware, base daemons
       ├─ /apps/<name>/      per-app prefixes
       ├─ /compat/<rt>/      alternate-runtime rootfs slices
       ├─ /data/<pkg>/       per-app persistent state
       └─ /flavors/<flavor>/ optional: prebuilt distro rootfs (flavor-<name>-base)
```

Sibling repos under `PeacockProject/`:

- **[Peacock](../Peacock/)** — Go build front-end. Builds the base-layer
  `.feather` packages and the `flavor-<name>-base` rootfs trees, and invokes
  `ftr` against a staging root during `peacock build`.
- **[peacock-ports](../peacock-ports/)** — manifest source. The same
  `package.toml` files Peacock builds become `.feather` archives that `ftr`
  installs, plus the install/OOBE blueprints PRP and the OOBE consume.
- **[PRP](../PRP/)** — recovery image and on-device installer. `prp-install`
  installs `peacock-base` + `device-<name>` at the target root with ftr, then
  runs the flavor's `install.toml` blueprint to lay its rootfs down under
  `/flavors/<name>`.
- **build-farm** (Phase 6, not yet created) — CI infrastructure that builds
  + signs `.feather` archives per `(port, flavor, arch)` triple and serves
  them via channeled repos (`stable` / `testing` / `unstable`).

## L1 package broker (`ftr-agent`)

The base rootfs is L1; a flavor is an L2 guest. A flavor user cannot run the
base's `ftr` directly, because the flavor has its own `/usr`. `ftr-agent`
closes that gap:

- `peacock-init` starts `/usr/bin/ftr-agent` before flavor entry. It stays in
  the L1 mount namespace, listens on `/run/peacock/ftr.sock`
  (`root:peacock-admin`, mode `0660`), and is restarted if it exits.
- `peacock-install` is a small static client. `peacock-init` copies it into
  the flavor at `/usr/local/bin/peacock-install` before entry, so a user in
  `peacock-admin` can run `peacock-install sync` then
  `peacock-install install <pkg>` without leaving L2.
- The protocol is length-prefixed TOML with six fixed verbs: `list`, `sync`,
  `info`, `install`, `remove`, `upgrade`. No shell, no arbitrary paths, no
  user-supplied options. Package names are validated in the agent.
- The agent runs `ftr` with `FTR_DB_ROOT=/var/lib/feather` and never passes
  `--allow-unsigned`. Repo signature verification stays in ftr. `install` and
  `upgrade` use the already-synced index, so `peacock-install sync` refreshes
  it on demand (for example after the flavor brings up Wi-Fi).
- Auth is `SO_PEERCRED` plus the peer's supplementary groups from
  `/proc/<pid>/status`; root and members of `peacock-admin` (GID 5000) are
  allowed. `peacock-admin` is created by the base and by every flavor account
  blueprint with the same GID.
- Every request is appended to `/var/log/peacock/audit.log`.

In the default `standard` profile this is a UX/least-privilege layer: L2 root
can bypass it. In the optional `hardened` profile it becomes the mutation
boundary once the mounts and credentials are tightened. `ftr` is never setuid
and carries no file capabilities.

## Status

The repo is well past Phase 2's "skeleton" milestone. Subcommand wiring is
real, the manifest parser works, the local install + uninstall path lands
files into the configured namespace, and the Phase 6 signed-repo client
(HTTPS sync, minisign/GPG signature verification on the index and per-archive)
is in place. `ftr flavor` resolves the base's `/etc/peacock/active-flavor`
pointer (falling back to a sole entry under `/flavors`, like `peacock-init`).
The `ftr-agent` broker and
`peacock-install` client are in place for the `standard` profile; hardened
credentials and the hardened repo/channel allowlist are still open. The
end-to-end "build farm publishes signed archives, device runs `ftr upgrade`"
loop still depends on the build-farm repo + production key ceremony, neither
of which exist yet.

Track open work in `Peacock/BACKLOG.md` (root-level cross-repo backlog).

## Surface

```
ftr install <pkg>...    install one or more packages
ftr remove [--root <path>] <pkg>...
                        remove an installed package (or from a staged tree)
ftr sync                refresh repository metadata
ftr upgrade [<pkg>...]  upgrade installed packages
ftr search <query>      search repositories for a package
ftr info <pkg>          show package metadata
ftr list                list installed packages
ftr files <pkg>         list files owned by an installed package
ftr index [options]     build a repo index.toml from a dir of .feather
ftr key <subcommand>    manage the local trust keyring
ftr flavor [--root <path>]
                        report the active base flavor
```

Auxiliary binaries built from the same tree:

```
ftr-agent               privileged L1 broker, started by peacock-init
peacock-install ...     unprivileged L2 client; copied into each flavor
```

Global flags: `--help` / `-h`, `--version` / `-V`. Install-time flags include
`--root <path>` (overlay `layout = "system"` files into a target root),
`--apps-prefix` / `--compat-prefix` / `--data-prefix` (prefix overrides), and
`--allow-unsigned` (only valid for `ftr install ./local.feather`; rejected
when the source is a configured repo).

## Quick start

Host prerequisites:

- A C99 compiler — `gcc` or `clang`.
- `make`. No autotools, no CMake.
- `curl` at runtime for HTTPS repo fetches (`wget` is the fallback).
- For development: `clangd` or similar for `compile_flags.txt`-driven LSP.

```sh
git clone https://github.com/PeacockProject/feather.git
cd feather
make build       # produces ./ftr, ./ftr-agent, ./peacock-install (static
                 # against the host libc by default; release artifacts are
                 # static against musl via the peacock-ports zig cc build)
make test        # runs the shell-driven smoke + repo round-trip tests
./ftr --help

# Build a tiny local archive and install it into a fake root:
./tools/ftr-sign --help              # signing helper
./ftr install ./my-package.feather   # local install path
```

Compiled with `-std=c99 -Wall -Wextra -Werror -pedantic`. C99 is the floor;
nothing newer.

A `peacock doctor`-style sweep for missing C-side prereqs would be nice but
isn't written yet.

## Project layout

```
feather/
├── doc/ftr.1.in        man page source
├── src/
│   ├── main.c            entrypoint + subcommand dispatch
│   ├── common.h          version, namespace paths, error helpers
│   ├── cmd_install.c     ftr install
│   ├── cmd_remove.c      ftr remove
│   ├── cmd_sync.c        ftr sync (Phase 6 repo client)
│   ├── cmd_upgrade.c     ftr upgrade
│   ├── cmd_search.c      ftr search
│   ├── cmd_info.c        ftr info
│   ├── cmd_list.c        ftr list
│   ├── cmd_files.c       ftr files
│   ├── cmd_flavor.c      ftr flavor
│   ├── cmd_index.c       ftr index
│   ├── cmd_key.c         ftr key
│   ├── agent.c           ftr-agent (privileged L1 broker)
│   ├── client.c          peacock-install (unprivileged L2 client)
│   ├── protocol.[ch]     length-prefixed TOML protocol
│   ├── manifest.[ch]     manifest parser
│   ├── install.[ch]      overlay logic (extract → place → record)
│   ├── resolve.[ch]      dependency resolver over repo metadata
│   ├── db.[ch]           local install DB at /var/lib/feather/local/
│   ├── repo.[ch]         repo client (curl + parse index.toml)
│   ├── verify.[ch]       minisign / GPG signature verification
│   ├── keyring.[ch]      local trust keyring
│   ├── util.[ch]         I/O + path helpers
│   ├── randombytes.c     RNG used by signing tools
│   └── vendor/           TOML parser, SHA-256, TweetNaCl Ed25519
├── tools/
│   ├── gen-keypair.c     minisign-style Ed25519 keypair generator
│   └── ftr-sign.c        sign an archive or index file
├── tests/                shell-driven smoke + round-trip tests
├── compile_flags.txt     clangd config
├── Makefile
├── LICENSE               GPL-3.0
└── README.md
```

## Who calls feather

- **Humans** on a Peacock device: `ftr install feather`,
  `ftr upgrade`, etc.
- **Flavor users** via `peacock-install`, which talks to `ftr-agent` on L1;
  the agent then invokes `ftr` with a fixed verb and validated package names.
- **PRP's `prp-install`** on-device: installs the base package set
  (`peacock-base` + `device-<name>`) at the target root, then runs the
  flavor's `install.toml` blueprint (`peacock-oobe --apply --kind install`)
  to fetch + extract the distro rootfs under `/flavors/<name>`.
- **The Peacock CLI** (`internal/feather/feather.go`) during `peacock build`:
  invokes `ftr install --root <staging root>` to place each built `.feather`
  at its declared layout in the base/flavor staging tree.
- **The build farm** (Phase 6) wraps the reverse direction: builds and signs
  `.feather` packages that ftr later installs.

## Where to go next

- **Cross-repo backlog** — `Peacock/BACKLOG.md`.
- **Install-layout schema** — `peacock-ports/SCHEMA.md`.
- **Install/OOBE blueprints** — `peacock-ports/blueprints/SCHEMA.md`.
- **Manifest source tree** — `peacock-ports/README.md`.
- **Peacock CLI side** — [`Peacock/README.md`](../Peacock/README.md).

## License

GPL-3.0 — see `LICENSE`. Matches pacman's licensing posture.

## Contributing

TODO. No `CONTRIBUTING.md` yet. Until one lands:

- Commits use `<area>: <subject>` (`install:`, `repo:`, `verify:`, `cleanup:`,
  `tooling:`, `tests:`, `docs:`).
- `make test` must pass.
- `clang-format -i` over touched files. Strict C99; no GCC extensions.
- Don't push to `main` directly while pre-release.
