#!/bin/sh
# Install a released EdgeClaw binary.
#
#   curl -fsSL https://raw.githubusercontent.com/edgeclaw-chat/edgeclaw/master/tools/install.sh | sh
#   sh tools/install.sh --pre                  # newest release, pre-releases included
#   sh tools/install.sh --tag v1.0.0-rc.1      # a specific tag
#   sh tools/install.sh --musl --dir ~/bin     # musl build, into ~/bin
#   sh tools/install.sh --dry-run              # print what it would do, fetch nothing
#
# Why a script rather than a fixed download URL
# ---------------------------------------------
# The release assets carry the tag in their name (`edgeclaw_amd64_linux_v1.0.0-rc.1.tar.gz`),
# which is what makes an archive identifiable a year later -- but it also means no URL
# written down in a README can point at "the newest release": the filename has to be built
# from a tag that does not exist yet. `releases/latest/download/<name>` cannot help -- it
# looks up an asset BY NAME, and the name itself needs the tag.
#
# Why the atom feed, not the API
# ------------------------------
# `api.github.com/repos/<repo>/releases` would give the tags as JSON, but it consumes one of
# the 60 anonymous API requests per hour shared by every IP behind a NAT -- the same budget
# the in-app `--update-check` already uses, and hitting it turns this installer into another
# consumer of a 403. The atom feed is served from github.com, needs no key or quota, and
# carries the tag of each release newest-first; --pre and the default stable choice are both
# made from that one list.
#
# The feed shows the 10 most recent releases, including pre-releases but not drafts. It has
# no explicit prerelease flag, so this script follows the project's own convention from
# release.yml: a tag containing '-' is a pre-release.
#
# Trust boundary
# --------------
# The archive is compared against the sha256 in the release's sha256sums.txt, which catches a
# truncated body, a wrong-platform asset, a stale CDN copy, and an archive swapped by anything
# other than GitHub itself.
#
# It does not prove authorship: both files come from the same place, so whoever can replace
# one can replace the other. The boundary is TLS to GitHub plus GitHub's access control --
# what Homebrew formulae and crates.io rely on. See docs/auto-update.zh.md.
#
# POSIX sh, no bashisms: this runs on whatever `sh` a container or a fresh macOS has.

set -eu

REPO="edgeclaw-chat/edgeclaw"
# The release feed is served by github.com, not api.github.com: no API key, and no share of
# the 60 anonymous API requests per hour that the in-app update check already competes for.
# It carries the tag of each release, newest first; see resolve_tag() for what it costs.
FEED="https://github.com/${REPO}/releases.atom"
DL="https://github.com/${REPO}/releases/download"

# Install location, resolved after the arguments are read: --dir must work on a machine
# where HOME is not set (a bare container, `su` without `-`). ~/.local/bin is the XDG-ish
# default that needs no root; macOS and most Linux distributions already have it on PATH, and
# MSYS/Git Bash maps $HOME the same way.
INSTALL_DIR=""

PIN_TAG=""
ALLOW_PRE=0
PREFER_MUSL=0
DRY_RUN=0

die() {
    printf 'install.sh: %s\n' "$1" >&2
    exit 1
}

usage() {
    cat <<'EOF'
Install a released EdgeClaw binary.

Usage: install.sh [options]

Options:
  --tag <tag>     Install this exact release (a pre-release works, e.g. v1.0.0-rc.1).
  --pre           When no --tag is given, allow the newest release to be a pre-release.
                  Without it, only a stable tag (one without '-') is chosen.
  --musl          On Linux, install the musl build instead of the glibc one.
  --dir <path>    Install into <path> instead of ~/.local/bin.
  --dry-run       Resolve and print tag, target and URL, then stop. Downloads no archive;
                  it still reads the release feed to resolve the tag.
  -h, --help      This text.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --tag)      [ $# -ge 2 ] || die "--tag needs a value"; PIN_TAG="$2"; shift 2 ;;
        --pre)      ALLOW_PRE=1; shift ;;
        --musl)     PREFER_MUSL=1; shift ;;
        --dir)      [ $# -ge 2 ] || die "--dir needs a value"; INSTALL_DIR="$2"; shift 2 ;;
        --dry-run)  DRY_RUN=1; shift ;;
        -h|--help)  usage; exit 0 ;;
        *)          usage >&2; die "unknown argument: $1" ;;
    esac
done

if [ -z "$INSTALL_DIR" ] && [ -n "${HOME:-}" ]; then
    INSTALL_DIR="${HOME}/.local/bin"
fi

# --------------------------------------------------------------------------- fetching

# One fetcher, chosen once. curl's -f turns a 404 into an error rather than a page of HTML
# being written to the archive; wget -q does the same by failing on HTTP errors.
#
# Neither present is not a dead end, so it does not read like one: macOS and every mainstream
# Linux ship curl, but a minimal container may have neither, and the archive can still be
# fetched by anything else. Say how, rather than only saying no.
if command -v curl >/dev/null 2>&1; then
    fetch() { curl -fsSL "$1"; }
    download() { curl -fsSL -o "$2" "$1"; }
elif command -v wget >/dev/null 2>&1; then
    fetch() { wget -qO- "$1"; }
    download() { wget -qO "$2" "$1"; }
else
    die "neither curl nor wget is available, so this script cannot download anything
Install one of them (for example: apt-get install -y curl), or download the release archive
directly with whatever the machine does have and unpack it:

  https://github.com/${REPO}/releases/latest

Each archive holds one self-contained binary; unpack it and run it. There is nothing to
configure."
fi

# ------------------------------------------------------------------- resolving the tag

# Emits one tag per line, newest first. The atom feed gives each release an id like
#   <id>tag:github.com,2008:Repository/1447922093/v0.1.11</id>
# and the trailing component after the numeric repository id is exactly the tag. Reading
# <id>, not <title>: other projects put arbitrary release titles there (nodejs publishes
# "2026-11-16, Version 27.0.0-alpha.0.1.1 (Alpha), ..."), while <id> is always the tag.
# The feed omits drafts -- they are invisible on the Releases page, so there is no path to
# their assets -- and shows pre-releases, which is what --pre needs.
list_tags() {
    # Fetch into a variable FIRST: `fetch | sed` would report sed's exit status (always 0)
    # and swallow a 404 / DNS failure from curl or wget. This way `|| die` sees it.
    _feed=$(fetch "$FEED") || die "could not read the release feed at ${FEED}
The release list is unavailable. Pass --tag <tag> to install a specific release without
consulting the feed."
    printf '%s\n' "$_feed" | sed -n \
        's|.*<id>tag:github.com,2008:Repository/[0-9]*/\([^<]*\)</id>.*|\1|p'
}

# A tag is spliced into both a URL and a temporary filename. Refuse anything outside the
# charset git tags here use (letters, digits, dot, underscore, plus, hyphen), and any '..':
# `--tag 'v1/../other'` would otherwise escape both the URL path and the temp directory.
check_tag() {
    case "$1" in
        ''|*[!A-Za-z0-9._+-]*) die "invalid release tag: $1" ;;
        *..*) die "invalid release tag: $1" ;;
    esac
}

resolve_tag() {
    if [ -n "$PIN_TAG" ]; then
        check_tag "$PIN_TAG"
        printf '%s\n' "$PIN_TAG"
        return 0
    fi

    tags=$(list_tags) || die "could not read the release feed at ${FEED}"
    [ -n "$tags" ] || die "the release feed at ${FEED} lists no releases"

    # release.yml marks a release as pre exactly when its tag contains '-'. Use the same
    # rule here so the two agree even when an API's prerelease flag would say otherwise.
    if [ "$ALLOW_PRE" = 1 ]; then
        tag=$(printf '%s\n' "$tags" | head -n 1)
    else
        tag=$(printf '%s\n' "$tags" | awk 'index($0, "-") == 0 { print; exit }')
    fi

    if [ -z "$tag" ]; then
        # Not a generic failure: this is the expected state before the first stable tag,
        # so say what to do instead of just reporting that nothing was found. The feed has
        # only the 10 most recent releases, so that is the honest scope of the statement.
        die "the 10 most recent releases are all pre-releases, so there is no stable one.
Pass --pre to install the newest release anyway, or --tag <tag> to choose one:
$(printf '%s\n' "$tags" | sed 's/^/  /')"
    fi
    printf '%s\n' "$tag"
}

# ------------------------------------------------------------------ platform selection

# Maps this machine onto one of the matrix targets in .github/workflows/release.yml. The
# names are not derivable from uname output, so the mapping is spelled out -- a wrong guess
# here would 404 at download time, which the error messages do cover, but an explicit table
# is easier to keep in step with the workflow's `target:` entries.
detect_target() {
    os=$(uname -s)
    machine=$(uname -m)

    case "$machine" in
        x86_64|amd64)           arch=amd64 ;;
        aarch64|arm64)          arch=aarch64 ;;
        armv7*|armv6*|armhf|arm) arch=arm ;;
        # RISC-V releases are musl static builds; there is no glibc variant.
        riscv64)                arch=riscv64 ;;
        riscv32)                arch=riscv32 ;;
        *) die "unsupported CPU architecture: ${machine}" ;;
    esac

    case "$os" in
        Linux)
            # RISC-V is published only as a musl static build; there is no glibc
            # variant, so it always carries the _musl suffix even without --musl.
            case "$arch" in
                riscv*) target="edgeclaw_${arch}_linux_musl" ;;
                *)      target="edgeclaw_${arch}_linux" ;;
            esac
            if [ "$PREFER_MUSL" = 1 ] && [ "$arch" != riscv64 ] && [ "$arch" != riscv32 ]; then
                target="${target}_musl"
            fi
            ;;
        Darwin)
            # Only an Apple Silicon build is published; there is no amd64 macOS target.
            [ "$arch" = aarch64 ] || die "no macOS build for ${machine} -- only aarch64 is published"
            if [ "$PREFER_MUSL" = 1 ]; then
                die "--musl applies to Linux only"
            fi
            target="edgeclaw_aarch64_macos"
            ;;
        MINGW*|MSYS*|CYGWIN*)
            [ "$arch" = amd64 ] || die "no Windows build for ${machine} -- only amd64 is published"
            if [ "$PREFER_MUSL" = 1 ]; then
                die "--musl applies to Linux only"
            fi
            target="edgeclaw_amd64_windows"
            ;;
        *)
            die "unsupported operating system: ${os}"
            ;;
    esac

    printf '%s\n' "$target"
}

# ------------------------------------------------------------------------------- main

target=$(detect_target)
tag=$(resolve_tag)
asset="${target}_${tag}.tar.gz"
url="${DL}/${tag}/${asset}"

if [ "$DRY_RUN" = 1 ]; then
    printf 'tag       %s\n' "$tag"
    printf 'target    %s\n' "$target"
    printf 'asset     %s\n' "$asset"
    printf 'url       %s\n' "$url"
    if [ -n "$INSTALL_DIR" ]; then
        printf 'installdir %s\n' "$INSTALL_DIR"
    else
        printf 'installdir (none: HOME is unset, pass --dir <path>)\n'
    fi
    exit 0
fi

# Refuse now rather than after the download: with nowhere to put the binary, fetching it is
# only wasted time, and the failure would otherwise be reported against the download.
if [ -z "$INSTALL_DIR" ]; then
    die "HOME is not set, so there is no default install directory -- pass --dir <path>"
fi

# A temp directory outside the install dir, so a failed download leaves nothing behind that
# looks installed. $$ keeps two concurrent runs from deleting each other's work.
tmp=$(mktemp -d "${TMPDIR:-/tmp}/edgeclaw-install.XXXXXX") || die "could not create a temp directory"
trap 'rm -rf "$tmp"' EXIT INT TERM

# A failed download is not always "no such asset". curl/wget distinguish an HTTP
# error (a missing asset) from a local write failure -- a full disk, a read-only
# TMPDIR, a quota -- and the two need different advice. Exit 23 is curl's "write
# error"; wget uses 3 for the same. Capture the code before composing the message
# so a user with a disk problem is not sent chasing a nonexistent release asset.
download_archive() {
    # `||` keeps set -e from aborting the script on a non-zero download; the
    # assignment captures curl/wget's exit code for the message below.
    _rc=0
    download "$1" "$2" || _rc=$?
    [ "$_rc" -eq 0 ] && return 0
    case "$_rc" in
        22|8)  # curl: HTTP >=400 ; wget: server issued an error response
            die "download failed: $1 (HTTP error $_rc)
The tag may not have a ${target} asset. Check the assets at
https://github.com/${REPO}/releases/tag/${tag}" ;;
        23|3)  # curl: local write error ; wget: file write error
            die "download failed: $1 (could not write the file, exit $_rc)
This is a LOCAL filesystem problem, not a missing release asset. The download
directory '${tmp}' may be full, read-only, or over quota. Set TMPDIR to a
writable directory with free space and retry, e.g.
  TMPDIR=/path/with/space sh $0 --tag ${tag}" ;;
        6|7|5|4|2)  # curl DNS/connect/proxy ; wget network/DNS/timeout
            die "download failed: $1 (network error $_rc)
github.com could not be reached. Check connectivity and retry." ;;
        *)
            die "download failed: $1 (exit $_rc)
The download failed for an unrecognised reason. Check the assets at
https://github.com/${REPO}/releases/tag/${tag}" ;;
    esac
}

printf 'Downloading %s (%s)\n' "$asset" "$tag"
download_archive "$url" "${tmp}/${asset}"

# ── what was actually downloaded ────────────────────────────────────────────────────────
# The archive is compared against the sha256 the release publishes next to it. That catches a
# truncated body, a wrong-platform asset, a stale CDN copy, and an archive swapped by anything
# that is not GitHub itself.
#
# What it does NOT do is prove authorship. `sha256sums.txt` is served from the same place as
# the archive, so whoever can replace one can replace the other, and this check would then
# agree with itself. The remaining boundary is TLS to GitHub plus GitHub's own access control
# over the repository and its releases -- the same boundary Homebrew formulae and crates.io
# rely on. Signing the release would move that boundary to "whoever holds the key"; it was
# built, weighed, and dropped as more key management than this project's threat model
# justifies. See the trust-boundary section of docs/auto-update.zh.md.
#
# A missing checksum is fatal rather than a warning: an archive nobody can check is the case
# where the comparison silently does nothing.
verify_archive() {
    _sums="${tmp}/sha256sums.txt"
    _sums_url="${DL}/${tag}/sha256sums.txt"

    download "$_sums_url" "$_sums" || die "could not download ${_sums_url}
This release was published without checksums, so the archive cannot be checked and will not
be installed. Use a release that includes sha256sums.txt, or build from source."

    _want=$(awk -v a="$asset" '$2 == a { print $1 }' "$_sums")
    [ -n "$_want" ] || die "${asset} is not listed in sha256sums.txt
The release does not cover this platform's archive, so it cannot be checked."

    # macOS ships `shasum`, most Linux and Git-Bash ship `sha256sum`; this script runs on
    # all of them and has no other hashing option.
    if command -v sha256sum >/dev/null 2>&1; then
        _have=$(sha256sum "${tmp}/${asset}" | cut -d' ' -f1)
    else
        _have=$(shasum -a 256 "${tmp}/${asset}" | cut -d' ' -f1)
    fi
    [ "$_have" = "$_want" ] || die "the downloaded archive does not match its checksum
  expected $_want
  got      $_have
The download is corrupt or was replaced in transit. Delete it and run the script again."

    printf 'Verified checksum\n'
}
verify_archive

# Checks the gzip stream end to end before anything is unpacked or installed: a truncated
# download fails here rather than as a corrupt binary later.
tar -tzf "${tmp}/${asset}" >/dev/null 2>&1 || die "the downloaded archive is not a valid tarball"

# The tarball holds one directory named after the target. Look the binary up instead of
# reconstructing the path: that is what the release workflow's own Unpack step does, after a
# reconstructed path silently produced "produced no binary" on a build that had just linked.
mkdir "${tmp}/x"
tar -xzf "${tmp}/${asset}" -C "${tmp}/x" || die "could not extract the archive"

# The candidate order is per-platform, and that is not cosmetic. On MSYS/Git Bash,
# `[ -f .../edgeclaw ]` returns TRUE when only `edgeclaw.exe` exists -- the runtime appends
# the extension when the literal name is missing -- so testing the extension-less name first
# on Windows yields a path whose basename is "edgeclaw", and the binary would be installed
# without its extension. The release workflow hit the same trap in its Unpack step, which is
# why that step reads the archive's contents instead of guessing a name.
case "$target" in
    *_windows) names="edgeclaw.exe edgeclaw" ;;
    *)         names="edgeclaw edgeclaw.exe" ;;
esac

binary=""
for name in $names; do
    for candidate in "${tmp}"/x/*/"$name"; do
        if [ -f "$candidate" ]; then
            binary="$candidate"
            break
        fi
    done
    if [ -n "$binary" ]; then
        break
    fi
done
[ -n "$binary" ] || die "the archive contains no edgeclaw binary"

mkdir -p "$INSTALL_DIR" || die "could not create ${INSTALL_DIR}"
[ -w "$INSTALL_DIR" ] || die "${INSTALL_DIR} is not writable"

dest="${INSTALL_DIR}/${binary##*/}"

# Move into place atomically and in one filesystem: a reader either sees the old binary or
# the new one, never a half-written file. `install` would copy through the same buffer but
# is not in busybox-less minimal images often enough to rely on.
cp "$binary" "${dest}.tmp.$$" || die "could not write into ${INSTALL_DIR}"
chmod 0755 "${dest}.tmp.$$"
mv -f "${dest}.tmp.$$" "$dest" || die "could not move the binary into place"

printf 'Installed %s\n' "$dest"

case ":${PATH}:" in
    *":${INSTALL_DIR}:"*) ;;
    *)
        printf '\n%s is not on your PATH. Add it, for example:\n' "$INSTALL_DIR"
        printf '  echo '\''export PATH="%s:$PATH"'\'' >> ~/.profile\n' "$INSTALL_DIR"
        ;;
esac
