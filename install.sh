#!/usr/bin/env bash
# ==============================================================================
# BPRecomp — One-Command macOS Installer
# Burnout Paradise: The Ultimate Box (Native Apple Silicon Static Recompilation)
#
# Usage (from anywhere):
#   curl -fsSL https://raw.githubusercontent.com/miloshimself/BPRecomp/main/install.sh | bash
#
# Usage (from a cloned repo):
#   ./install.sh ["/path/to/Burnout Paradise"]
# ==============================================================================
set -euo pipefail

REPO_URL="https://github.com/miloshimself/BPRecomp.git"
APP_NAME="Burnout Paradise - The Ultimate Box.app"

GAME_DIR_ARG=""
CLONE_DIR="${HOME}/BPRecomp"
BUNDLE_GAME=1
INSTALL_APPS="ask"   # ask | yes | no
VALIDATE_ONLY=0

# Colors when attached to a terminal
if [[ -t 1 ]]; then
    BOLD=$'\033[1m'
    GREEN=$'\033[0;32m'
    YELLOW=$'\033[0;33m'
    RED=$'\033[0;31m'
    CYAN=$'\033[0;36m'
    RESET=$'\033[0m'
else
    BOLD=""; GREEN=""; YELLOW=""; RED=""; CYAN=""; RESET=""
fi

info()  { printf "%s==>%s %s%s%s\n" "${CYAN}${BOLD}" "${RESET}" "${BOLD}" "$*" "${RESET}"; }
ok()    { printf "%s  ✓%s %s\n" "${GREEN}${BOLD}" "${RESET}" "$*"; }
warn()  { printf "%s  !%s %s\n" "${YELLOW}${BOLD}" "${RESET}" "$*" >&2; }
die()   { printf "%sError:%s %s\n" "${RED}${BOLD}" "${RESET}" "$*" >&2; exit 1; }

can_prompt() {
    [[ -r /dev/tty && -w /dev/tty ]]
}

ask_yn() {
    local prompt="$1" default="${2:-y}" ans=""
    if ! can_prompt; then
        [[ "${default}" == "y" ]]
        return
    fi
    if [[ "${default}" == "y" ]]; then
        printf "%s [Y/n] " "${prompt}" >/dev/tty
    else
        printf "%s [y/N] " "${prompt}" >/dev/tty
    fi
    IFS= read -r ans </dev/tty || ans=""
    ans="$(printf "%s" "${ans}" | tr '[:upper:]' '[:lower:]')"
    if [[ -z "${ans}" ]]; then ans="${default}"; fi
    [[ "${ans}" == "y" || "${ans}" == "yes" ]]
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --game-dir)       GAME_DIR_ARG="$2"; shift 2 ;;
        --install-dir)    CLONE_DIR="$2"; shift 2 ;;
        --bundle-game)    BUNDLE_GAME=1; shift ;;
        --no-bundle-game) BUNDLE_GAME=0; shift ;;
        --applications)   INSTALL_APPS="yes"; shift ;;
        --no-applications) INSTALL_APPS="no"; shift ;;
        --validate-only)  VALIDATE_ONLY=1; shift ;;
        --help|-h)
            cat <<EOF
BPRecomp — One-Command macOS Installer

Usage:
  ./install.sh [options] [path-to-game-folder]

Options:
  --game-dir <path>     Path to your Burnout Paradise: The Ultimate Box PC folder
  --install-dir <path>  Where to clone BPRecomp if run outside the repo (default: ~/BPRecomp)
  --bundle-game         Bundle game files inside the .app (default; self-contained app)
  --no-bundle-game      Keep game files external instead of bundling inside the .app
  --applications        Automatically install the app into /Applications
  --no-applications     Do not copy the app into /Applications
  --validate-only       Validate your PC game folder and exit without building
  -h, --help            Show this help message
EOF
            exit 0
            ;;
        -*)
            die "Unknown option: $1 (use --help for usage)"
            ;;
        *)
            if [[ -z "${GAME_DIR_ARG}" ]]; then
                GAME_DIR_ARG="$1"
            else
                die "Unexpected extra argument: $1"
            fi
            shift
            ;;
    esac
done

echo ""
echo "${BOLD}========================================================================${RESET}"
echo "${BOLD}  BPRecomp — Burnout Paradise: The Ultimate Box (Native macOS ARM64)${RESET}"
echo "${BOLD}========================================================================${RESET}"
echo ""

# ------------------------------------------------------------------------------
# 1. System Requirements Check
# ------------------------------------------------------------------------------
info "Checking macOS & Apple Silicon requirements"
[[ "$(uname -s)" == "Darwin" ]] || die "BPRecomp requires macOS on Apple Silicon."
[[ "$(uname -m)" == "arm64" ]]  || die "BPRecomp currently requires an Apple Silicon Mac (M1/M2/M3/M4)."

MACOS_MAJOR="$(sw_vers -productVersion | awk -F. '{print $1}')"
if [[ -n "${MACOS_MAJOR}" && "${MACOS_MAJOR}" -lt 14 ]]; then
    die "macOS 14.0 (Sonoma) or later is required (detected $(sw_vers -productVersion))."
fi
ok "Apple Silicon ($(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo arm64)), macOS $(sw_vers -productVersion)"

# Check Xcode Command Line Tools
if ! xcode-select -p >/dev/null 2>&1 || ! command -v clang >/dev/null 2>&1; then
    warn "Xcode Command Line Tools are required to compile the recompiled game."
    xcode-select --install 2>/dev/null || true
    die "Please complete the Xcode Command Line Tools popup installation, then re-run this installer."
fi
ok "Xcode Command Line Tools installed"

# Ensure Homebrew is on PATH if installed at standard Apple Silicon prefix
if ! command -v brew >/dev/null 2>&1 && [[ -x /opt/homebrew/bin/brew ]]; then
    eval "$(/opt/homebrew/bin/brew shellenv)"
fi

if [[ "${VALIDATE_ONLY}" -eq 0 ]]; then
    if ! command -v brew >/dev/null 2>&1; then
        warn "Homebrew was not found."
        echo "  Install Homebrew first from https://brew.sh with:"
        echo '    /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"'
        die "Please install Homebrew, then re-run this installer."
    fi

    MISSING_PKGS=()
    command -v git >/dev/null 2>&1   || MISSING_PKGS+=(git)
    command -v cmake >/dev/null 2>&1 || MISSING_PKGS+=(cmake)
    brew list --formula sdl3 >/dev/null 2>&1     || MISSING_PKGS+=(sdl3)
    brew list --formula capstone >/dev/null 2>&1 || MISSING_PKGS+=(capstone)

    if [[ ${#MISSING_PKGS[@]} -gt 0 ]]; then
        info "Installing missing Homebrew dependencies: ${MISSING_PKGS[*]}"
        brew install "${MISSING_PKGS[@]}"
    fi
    ok "Build dependencies ready (cmake, sdl3, capstone)"
fi

# ------------------------------------------------------------------------------
# 2. Locate or Clone Repository
# ------------------------------------------------------------------------------
REPO_DIR=""
if [[ -f "${PWD}/CMakeLists.txt" && -d "${PWD}/recompiler" && -d "${PWD}/runtime" ]]; then
    REPO_DIR="${PWD}"
elif [[ -n "${BASH_SOURCE[0]:-}" && -f "$(cd "$(dirname "${BASH_SOURCE[0]}")" 2>/dev/null && pwd)/CMakeLists.txt" ]]; then
    CAND="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    if [[ -d "${CAND}/recompiler" && -d "${CAND}/runtime" ]]; then
        REPO_DIR="${CAND}"
    fi
fi

if [[ -z "${REPO_DIR}" ]]; then
    if [[ -d "${CLONE_DIR}/.git" && -f "${CLONE_DIR}/CMakeLists.txt" ]]; then
        info "Using existing BPRecomp repository at ${CLONE_DIR}"
        REPO_DIR="${CLONE_DIR}"
        if [[ "${VALIDATE_ONLY}" -eq 0 ]]; then
            git -C "${REPO_DIR}" pull --ff-only || warn "Could not fast-forward ${REPO_DIR}; continuing with local checkout."
        fi
    else
        info "Cloning BPRecomp into ${CLONE_DIR}"
        git clone "${REPO_URL}" "${CLONE_DIR}"
        REPO_DIR="${CLONE_DIR}"
    fi
fi
cd "${REPO_DIR}"
ok "Repository: ${REPO_DIR}"

# ------------------------------------------------------------------------------
# 3. Locate & Validate User's PC Copy of Burnout Paradise: The Ultimate Box
# ------------------------------------------------------------------------------
find_exe_ci() {
    local dir="$1"
    [[ -d "${dir}" ]] || return 1
    find "${dir}" -maxdepth 1 -iname 'burnoutparadise.exe' -print -quit 2>/dev/null
}

GAME_DIR="${GAME_DIR_ARG}"
if [[ -z "${GAME_DIR}" ]]; then
    if [[ -n "$(find_exe_ci "${REPO_DIR}/game" || true)" ]]; then
        GAME_DIR="${REPO_DIR}/game"
        ok "Found existing game folder at ${GAME_DIR}"
    fi
fi

if [[ -z "${GAME_DIR}" ]]; then
    info "Please select your Burnout Paradise: The Ultimate Box (PC v1.1.0.0) folder"
    if command -v osascript >/dev/null 2>&1 && [[ -z "${SSH_CONNECTION:-}" ]]; then
        echo "  Opening macOS Finder folder picker..."
        PICKED="$(osascript -e 'POSIX path of (choose folder with prompt "Select your Burnout Paradise: The Ultimate Box (PC) installation folder (containing BurnoutParadise.exe):")' 2>/dev/null || true)"
        if [[ -n "${PICKED}" ]]; then
            GAME_DIR="${PICKED%/}"
        fi
    fi
    if [[ -z "${GAME_DIR}" ]] && can_prompt; then
        echo "  Drag and drop your Burnout Paradise PC folder here and press Enter:" >/dev/tty
        printf "  Folder path: " >/dev/tty
        IFS= read -r RAW_PATH </dev/tty || RAW_PATH=""
        # Strip surrounding quotes/spaces and Finder drag-drop backslash escapes
        RAW_PATH="${RAW_PATH#"${RAW_PATH%%[![:space:]]*}"}"
        RAW_PATH="${RAW_PATH%"${RAW_PATH##*[![:space:]]}"}"
        RAW_PATH="${RAW_PATH%\"}"; RAW_PATH="${RAW_PATH#\"}"
        RAW_PATH="${RAW_PATH%\'}"; RAW_PATH="${RAW_PATH#\'}"
        GAME_DIR="${RAW_PATH//\\ / }"
    fi
fi

[[ -n "${GAME_DIR}" ]] || die "No game folder selected. Re-run with: ./install.sh \"/path/to/Burnout Paradise\""
[[ -d "${GAME_DIR}" ]] || die "Game folder does not exist: ${GAME_DIR}"
GAME_DIR="$(cd "${GAME_DIR}" && pwd)"

info "Validating Burnout Paradise PC files in: ${GAME_DIR}"
EXE_PATH="$(python3 - "${GAME_DIR}" <<'PY'
import os, struct, sys

game_dir = sys.argv[1]

def find_ci(parent, target):
    t = target.lower()
    try:
        for name in os.listdir(parent):
            if name.lower() == t:
                return os.path.join(parent, name)
    except OSError:
        return None
    return None

exe_path = find_ci(game_dir, "BurnoutParadise.exe")
if not exe_path or not os.path.isfile(exe_path):
    sys.stderr.write(
        "ERROR: BurnoutParadise.exe was not found in:\n"
        f"  {game_dir}\n"
        "Make sure you selected the root folder of your Burnout Paradise: The Ultimate Box PC installation.\n"
    )
    sys.exit(1)

with open(exe_path, "rb") as f:
    data = f.read()

if len(data) < 0x1000 or data[:2] != b"MZ":
    sys.stderr.write(f"ERROR: {exe_path} is not a valid Windows executable.\n")
    sys.exit(1)

pe_off = struct.unpack_from("<I", data, 0x3C)[0]
if pe_off + 26 > len(data) or data[pe_off:pe_off+4] != b"PE\x00\x00":
    sys.stderr.write(f"ERROR: {exe_path} has an invalid PE header.\n")
    sys.exit(1)

opt_magic = struct.unpack_from("<H", data, pe_off + 24)[0]
if opt_magic == 0x020B:
    sys.stderr.write(
        "ERROR: This executable is 64-bit (likely Burnout Paradise Remastered).\n"
        "BPRecomp requires the original 32-bit Burnout Paradise: The Ultimate Box (PC v1.1.0.0).\n"
    )
    sys.exit(1)
if opt_magic != 0x010B:
    sys.stderr.write(f"ERROR: Unsupported PE format (magic=0x{opt_magic:04X}). Expected 32-bit PE32.\n")
    sys.exit(1)

num_sec = struct.unpack_from("<H", data, pe_off + 6)[0]
opt_sz  = struct.unpack_from("<H", data, pe_off + 20)[0]
img_base = struct.unpack_from("<I", data, pe_off + 52)[0]

text_start = text_end = 0
sections = []
for i in range(num_sec):
    off = pe_off + 24 + opt_sz + i * 40
    name = data[off:off+8].split(b"\x00", 1)[0].decode("ascii", "ignore")
    vsz, vaddr, rsz, roff = struct.unpack_from("<IIII", data, off + 8)
    sections.append((name, img_base + vaddr, img_base + vaddr + max(vsz, rsz), roff, rsz))
    if name == ".text":
        text_start = img_base + vaddr
        text_end = img_base + vaddr + vsz

if text_start == 0:
    sys.stderr.write(
        "ERROR: Could not find an unencrypted .text code section in BurnoutParadise.exe.\n"
        "Your executable may be DRM-packed/encrypted. BPRecomp requires an unwrapped PC v1.1.0.0 executable.\n"
    )
    sys.exit(1)

entry_va = img_base + struct.unpack_from("<I", data, pe_off + 40)[0]
if not (text_start <= entry_va < text_end):
    entry_sec = next((n for n, s, e, _, _ in sections if s <= entry_va < e), "unknown")
    sys.stderr.write(
        f"ERROR: The entry point (0x{entry_va:08X}) is in section '{entry_sec}', not .text.\n"
        "This executable appears to be DRM-wrapped (for example, the Steam edition's .bind wrapper),\n"
        "which BPRecomp does not support. An unwrapped 32-bit PC v1.1.0.0 executable is required.\n"
    )
    sys.exit(1)

# Verify AEMS host table at 0x00B15598 points into .text (verifies PC v1.1.0.0 binary layout)
def read_u32_va(va):
    for _, s, e, roff, rsz in sections:
        if s <= va < e and (va - s) + 4 <= rsz:
            return struct.unpack_from("<I", data, roff + (va - s))[0]
    return None

aems_ok = 0
for i in range(8):
    v = read_u32_va(0x00B15598 + i * 4)
    if v is not None and text_start <= v < text_end:
        aems_ok += 1

if aems_ok < 8:
    sys.stderr.write(
        "ERROR: BurnoutParadise.exe does not match the expected PC v1.1.0.0 (The Ultimate Box) binary layout.\n"
        "If you have an older v1.0.0.0 copy or a DRM-packed executable, please update to v1.1.0.0 first.\n"
    )
    sys.exit(1)

missing = []
for req in ("SOUND", "VEHICLES", "GUIAPT"):
    p = find_ci(game_dir, req)
    if not p or not os.path.isdir(p):
        missing.append(req)

sound_dir = find_ci(game_dir, "SOUND")
aems_dir = find_ci(sound_dir, "AEMS") if sound_dir else None
if not aems_dir or not os.path.isdir(aems_dir):
    missing.append("SOUND/AEMS")

shaders_bndl = find_ci(game_dir, "SHADERS.BNDL")
if not shaders_bndl or not os.path.isfile(shaders_bndl):
    missing.append("SHADERS.BNDL")

if missing:
    sys.stderr.write(
        "ERROR: Your game folder appears incomplete. Missing required subdirectories:\n"
        f"  {', '.join(missing)}\n"
        "Please select the complete Burnout Paradise: The Ultimate Box PC installation folder.\n"
    )
    sys.exit(1)

print(exe_path)
PY
)"

ok "Verified Burnout Paradise: The Ultimate Box (PC v1.1.0.0) & game assets"

if [[ "${VALIDATE_ONLY}" -eq 1 ]]; then
    ok "Validation passed (--validate-only). Exiting without building."
    exit 0
fi

# ------------------------------------------------------------------------------
# 4. Build Recompiler Tools & Statically Recompile User's Binary
# ------------------------------------------------------------------------------
NCPU="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"

info "Step 1/4 — Building static recompiler tools (bp_recomp & bp_recomp_aems)"
cmake -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build --target bp_recomp bp_recomp_aems -j"${NCPU}"
ok "Recompiler tools built"

info "Step 2/4 — Statically recompiling BurnoutParadise.exe & AEMS audio DSP modules"
./build/recompiler/bp_recomp "${EXE_PATH}" --emit-dir generated
./build/recompiler/bp_recomp_aems "${EXE_PATH}" "${GAME_DIR}" generated/recomp_aems.c
ok "Static recompilation complete"

info "Step 3/4 — Compiling native Apple Silicon (ARM64) game & Metal runtime (${NCPU} cores)"
cmake -B build -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build --target BurnoutParadise -j"${NCPU}"
ok "Native ARM64 BurnoutParadise binary compiled"

info "Step 4/4 — Packaging ${APP_NAME}"
if [[ "${BUNDLE_GAME}" -eq 1 ]]; then
    ./tools/package_app.sh --bundle-game "${GAME_DIR}"
else
    ./tools/package_app.sh --game-dir "${GAME_DIR}"
    # Remember the external game directory so the app finds it from anywhere
    mkdir -p "${HOME}/Library/Application Support/BurnoutParadise"
    printf "%s\n" "${GAME_DIR}" > "${HOME}/Library/Application Support/BurnoutParadise/game_path.txt"
fi
ok "Packaged ${REPO_DIR}/${APP_NAME}"

# ------------------------------------------------------------------------------
# 5. Optionally Install into /Applications & Launch
# ------------------------------------------------------------------------------
FINAL_APP="${REPO_DIR}/${APP_NAME}"

DO_APPS=0
if [[ "${INSTALL_APPS}" == "yes" ]]; then
    DO_APPS=1
elif [[ "${INSTALL_APPS}" == "ask" ]]; then
    echo ""
    if ask_yn "Install \"${APP_NAME}\" into /Applications?" "y"; then
        DO_APPS=1
    fi
fi

if [[ "${DO_APPS}" -eq 1 ]]; then
    DEST_APP="/Applications/${APP_NAME}"
    info "Installing to ${DEST_APP}"
    if [[ -w /Applications ]]; then
        rm -rf "${DEST_APP}"
        if ! cp -cR "${FINAL_APP}" "${DEST_APP}" 2>/dev/null; then
            rm -rf "${DEST_APP}"
            cp -R "${FINAL_APP}" "${DEST_APP}"
        fi
    else
        sudo rm -rf "${DEST_APP}"
        sudo cp -R "${FINAL_APP}" "${DEST_APP}"
    fi
    FINAL_APP="${DEST_APP}"
    ok "Installed to ${FINAL_APP}"
fi

echo ""
echo "${GREEN}${BOLD}========================================================================${RESET}"
echo "${GREEN}${BOLD}  Installation complete!${RESET}"
echo "${GREEN}${BOLD}========================================================================${RESET}"
echo "  App:       ${FINAL_APP}"
echo "  Saves:     ${HOME}/Library/Application Support/BurnoutParadise"
echo "  Shortcuts: Cmd+F / Option+Enter (fullscreen), Cmd+Q (quit)"
echo ""

if can_prompt && ask_yn "Launch Burnout Paradise: The Ultimate Box now?" "y"; then
    open "${FINAL_APP}"
fi
