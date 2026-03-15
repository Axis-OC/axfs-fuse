#!/bin/bash
#═══════════════════════════════════════════════════════════════
#  AxisOS AXFS FUSE Driver — Linux Build Script
#
#  Prerequisites:
#    sudo apt install libfuse-dev pkg-config gcc
#    (or: sudo pacman -S fuse2 pkg-config gcc)
#
#  Usage:
#    chmod +x build.sh
#    ./build.sh              # build everything
#    ./build.sh clean        # remove build artifacts
#    ./build.sh fuse         # build only the FUSE driver
#    ./build.sh tool         # build only the CLI tool
#    ./build.sh release      # optimized build
#    ./build.sh debug        # debug build with sanitizers
#═══════════════════════════════════════════════════════════════

set -e

# ── Configuration ──────────────────────────────────────────────

CC="${CC:-gcc}"
STD="-std=c99"
WARNINGS="-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers"

SRC_DIR="."
BUILD_DIR="build"
BIN_DIR="bin"

LIB_SRC="${SRC_DIR}/axfs_lib.c"
FUSE_SRC="${SRC_DIR}/axfs_fuse.c"
TOOL_SRC="${SRC_DIR}/axfs_tool.c"

FUSE_BIN="${BIN_DIR}/axfs_mount"
TOOL_BIN="${BIN_DIR}/axfs_tool"
LIB_OBJ="${BUILD_DIR}/axfs_lib.o"

# ── Colors ─────────────────────────────────────────────────────

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
BOLD='\033[1m'
NC='\033[0m'

info()  { echo -e "${CYAN}[INFO]${NC}  $*"; }
ok()    { echo -e "${GREEN}[  OK]${NC}  $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC}  $*"; }
fail()  { echo -e "${RED}[FAIL]${NC}  $*"; exit 1; }

# ── Dependency Check ──────────────────────────────────────────

check_deps() {
    info "Checking dependencies..."

    if ! command -v "${CC}" &>/dev/null; then
        fail "Compiler '${CC}' not found. Install gcc or set CC=<compiler>"
    fi

    if ! command -v pkg-config &>/dev/null; then
        fail "pkg-config not found. Install: sudo apt install pkg-config"
    fi

    if ! pkg-config --exists fuse 2>/dev/null; then
        # Try fuse2 (Arch Linux names it differently)
        if ! pkg-config --exists fuse2 2>/dev/null; then
            fail "libfuse not found. Install: sudo apt install libfuse-dev"
        fi
        FUSE_PKG="fuse2"
    else
        FUSE_PKG="fuse"
    fi

    ok "Compiler: ${CC} ($(${CC} --version | head -1))"
    ok "FUSE:     ${FUSE_PKG} ($(pkg-config --modversion ${FUSE_PKG}))"
}

# ── Source File Check ─────────────────────────────────────────

check_sources() {
    local missing=0

    for f in "ctemplates.h" "axfs_lib.h" "axfs_lib.c" "axfs_fuse.c"; do
        if [ ! -f "${SRC_DIR}/${f}" ]; then
            warn "Missing: ${f}"
            missing=1
        fi
    done

    if [ "${missing}" -eq 1 ]; then
        fail "Source files missing. Expected layout:\n" \
             "  ctemplates.h   — C generics library\n" \
             "  axfs_lib.h     — AXFS library header\n" \
             "  axfs_lib.c     — AXFS library implementation\n" \
             "  axfs_fuse.c    — FUSE driver\n" \
             "  axfs_tool.c    — CLI tool (optional)"
    fi

    ok "All required source files present"
}

# ── Build Functions ───────────────────────────────────────────

setup_dirs() {
    mkdir -p "${BUILD_DIR}" "${BIN_DIR}"
}

build_lib() {
    info "Compiling axfs_lib.c → ${LIB_OBJ}"
    ${CC} ${STD} ${WARNINGS} ${CFLAGS} \
        -c "${LIB_SRC}" \
        -o "${LIB_OBJ}" \
        $(pkg-config --cflags ${FUSE_PKG} 2>/dev/null || true)
    ok "Library object built"
}

build_fuse() {
    local FUSE_CFLAGS=$(pkg-config --cflags ${FUSE_PKG})
    local FUSE_LIBS=$(pkg-config --libs ${FUSE_PKG})

    info "Compiling axfs_fuse.c → ${FUSE_BIN}"
    ${CC} ${STD} ${WARNINGS} ${CFLAGS} \
        ${FUSE_CFLAGS} \
        "${FUSE_SRC}" "${LIB_OBJ}" \
        -o "${FUSE_BIN}" \
        ${FUSE_LIBS} -lpthread ${LDFLAGS}
    ok "FUSE driver built: ${FUSE_BIN}"
}

build_tool() {
    if [ ! -f "${TOOL_SRC}" ]; then
        warn "axfs_tool.c not found — skipping CLI tool"
        return 0
    fi

    info "Compiling axfs_tool.c → ${TOOL_BIN}"
    ${CC} ${STD} ${WARNINGS} ${CFLAGS} \
        "${TOOL_SRC}" "${LIB_OBJ}" \
        -o "${TOOL_BIN}" ${LDFLAGS}
    ok "CLI tool built: ${TOOL_BIN}"
}

do_clean() {
    info "Cleaning build artifacts..."
    rm -rf "${BUILD_DIR}" "${BIN_DIR}"
    ok "Clean complete"
}

# ── Build Profiles ────────────────────────────────────────────

profile_default() {
    CFLAGS="${CFLAGS:--O2}"
    info "Build profile: default (${CFLAGS})"
}

profile_release() {
    CFLAGS="-O2 -DNDEBUG -s"
    LDFLAGS="-s"
    info "Build profile: release (optimized, stripped)"
}

profile_debug() {
    CFLAGS="-O0 -g3 -DDEBUG -fsanitize=address,undefined -fno-omit-frame-pointer"
    LDFLAGS="-fsanitize=address,undefined"
    info "Build profile: debug (sanitizers, symbols)"
}

# ── Summary ───────────────────────────────────────────────────

print_summary() {
    echo ""
    echo -e "${BOLD}═══════════════════════════════════════════${NC}"
    echo -e "${BOLD}  Build Complete${NC}"
    echo -e "${BOLD}═══════════════════════════════════════════${NC}"

    if [ -f "${FUSE_BIN}" ]; then
        local fuse_size=$(du -h "${FUSE_BIN}" | cut -f1)
        echo -e "  FUSE driver:  ${GREEN}${FUSE_BIN}${NC}  (${fuse_size})"
    fi
    if [ -f "${TOOL_BIN}" ]; then
        local tool_size=$(du -h "${TOOL_BIN}" | cut -f1)
        echo -e "  CLI tool:     ${GREEN}${TOOL_BIN}${NC}  (${tool_size})"
    fi

    echo ""
    echo -e "  ${CYAN}Usage:${NC}"
    echo -e "    ${FUSE_BIN} disk.bin                  # mount all AXFS partitions"
    echo -e "    ${FUSE_BIN} disk.bin /mnt/axfs        # mount first on /mnt/axfs"
    if [ -f "${TOOL_BIN}" ]; then
        echo -e "    ${TOOL_BIN} disk.bin info             # show volume info"
        echo -e "    ${TOOL_BIN} disk.bin ls /             # list root directory"
        echo -e "    ${TOOL_BIN} disk.bin cat /kernel.lua  # print file contents"
    fi
    echo ""
    echo -e "  ${YELLOW}Unmount:${NC}  fusermount -u /tmp/axfs_*  (or Ctrl+C)"
    echo ""
}

# ── Main ──────────────────────────────────────────────────────

main() {
    echo -e "${BOLD}AxisOS AXFS Build System (Linux)${NC}"
    echo ""

    case "${1:-all}" in
        clean)
            do_clean
            exit 0
            ;;
        release)
            profile_release
            ;;
        debug)
            profile_debug
            ;;
        fuse|tool|all)
            profile_default
            ;;
        help|--help|-h)
            echo "Usage: $0 [all|fuse|tool|release|debug|clean|help]"
            exit 0
            ;;
        *)
            warn "Unknown target: $1"
            echo "Usage: $0 [all|fuse|tool|release|debug|clean|help]"
            exit 1
            ;;
    esac

    check_deps
    check_sources
    setup_dirs
    build_lib

    case "${1:-all}" in
        fuse)
            build_fuse
            ;;
        tool)
            build_tool
            ;;
        *)
            build_fuse
            build_tool
            ;;
    esac

    print_summary
}

main "$@"