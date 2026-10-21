#!/usr/bin/env bash
# ---------------------------------------------------------------------------
#  build_linux.sh -- Compile Instant Meshes (Release, x86_64) sous Linux
#
#  CMake 3.x requis : CMake 4.x refuse le reglage
#  "cmake_policy(SET CMP0042 OLD)" du sous-module GLFW.
#  GCC 11 (Rocky 9, Ubuntu 22.04) et GCC 14 (gcc-toolset-14) sont testes.
#
#  Usage :  ./build_linux.sh            compile puis lance les tests
#           ./build_linux.sh clean      supprime build-linux/ avant de compiler
#           ./build_linux.sh package    compile, teste, puis cree
#                                       dist/InstantMeshes_<version>_Linux64.tar.gz
#  Resultat : build-linux/InstantMeshes
# ---------------------------------------------------------------------------
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$ROOT/build-linux"
DO_CLEAN=0
DO_PACKAGE=0
for arg in "$@"; do
    case "$arg" in
        clean)   DO_CLEAN=1 ;;
        package) DO_PACKAGE=1 ;;
        *) echo "[ERREUR] Argument inconnu : $arg (clean, package)"; exit 1 ;;
    esac
done

fail() { echo; echo "[ERREUR] $*"; exit 1; }

# --- Sous-modules (nanogui, tbb, ...) --------------------------------------
if [ ! -f "$ROOT/ext/nanogui/ext/glfw/CMakeLists.txt" ]; then
    echo "[INFO] Sous-modules absents, initialisation..."
    git -C "$ROOT" submodule update --init --recursive || fail "Impossible d'initialiser les sous-modules git."
fi

# --- CMake 3.x -------------------------------------------------------------
command -v cmake >/dev/null || fail "CMake introuvable (Rocky : sudo dnf install cmake, Ubuntu : sudo apt install cmake)."
CMAKE_MAJOR="$(cmake --version | head -1 | sed -E 's/[^0-9]*([0-9]+).*/\1/')"
if [ "$CMAKE_MAJOR" -ge 4 ]; then
    fail "$(cmake --version | head -1) : CMake 4 est incompatible avec le GLFW embarque, il faut un CMake 3.x."
fi
echo "[INFO] $(cmake --version | head -1), $(c++ --version | head -1)"

# --- Compilation -----------------------------------------------------------
if [ "$DO_CLEAN" = 1 ]; then
    echo "[INFO] Suppression de $BUILD_DIR"
    rm -rf "$BUILD_DIR"
fi
mkdir -p "$BUILD_DIR"
echo "[INFO] Configuration..."
cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release > "$BUILD_DIR/cmake.log" 2>&1 \
    || { tail -20 "$BUILD_DIR/cmake.log"; fail "La configuration a echoue (journal : $BUILD_DIR/cmake.log)."; }

# Des milliers d'avertissements viennent des bibliotheques embarquees (Eigen) :
# ils vont dans le journal, seules les erreurs sont affichees
echo "[INFO] Compilation (quelques minutes, journal : $BUILD_DIR/build.log)..."
if ! cmake --build "$BUILD_DIR" -j"$(nproc)" > "$BUILD_DIR/build.log" 2>&1; then
    grep -E " error|Error [0-9]|undefined reference" "$BUILD_DIR/build.log" | head -20
    fail "La compilation a echoue (journal : $BUILD_DIR/build.log)."
fi
[ -x "$BUILD_DIR/InstantMeshes" ] || fail "La compilation a echoue : $BUILD_DIR/InstantMeshes absent."
echo "[OK] Compilation terminee : $BUILD_DIR/InstantMeshes"

# --- Tests unitaires (cible im_tests) --------------------------------------
if [ -x "$BUILD_DIR/im_tests" ]; then
    echo "[INFO] Tests unitaires..."
    "$BUILD_DIR/im_tests" > "$BUILD_DIR/im_tests.log" 2>&1 \
        || { tail -20 "$BUILD_DIR/im_tests.log"; fail "Tests unitaires en echec (journal : $BUILD_DIR/im_tests.log)."; }
    grep " passed, " "$BUILD_DIR/im_tests.log"
    echo "[OK] Tests unitaires reussis"
fi

# --- Tests de bout en bout de la ligne de commande (Python 3 requis) -------
if command -v python3 >/dev/null; then
    echo "[INFO] Tests de la ligne de commande..."
    (cd "$ROOT" && python3 tests/test_cli.py "$BUILD_DIR/InstantMeshes") > "$BUILD_DIR/test_cli.log" 2>&1 \
        || { tail -20 "$BUILD_DIR/test_cli.log"; fail "Tests de la ligne de commande en echec (journal : $BUILD_DIR/test_cli.log)."; }
    grep " passed, " "$BUILD_DIR/test_cli.log"
    echo "[OK] Tests de la ligne de commande reussis"
else
    echo "[INFO] python3 introuvable, tests de la ligne de commande ignores"
fi

# --- Paquet ----------------------------------------------------------------
if [ "$DO_PACKAGE" = 1 ]; then
    VERSION="$(sed -nE 's/^#define INSTANT_MESHES_VERSION "([^"]+)".*/\1/p' "$ROOT/src/version.h")"
    NAME="InstantMeshes_${VERSION}_Linux64"
    STAGE="$BUILD_DIR/package/$NAME"
    rm -rf "$BUILD_DIR/package"
    mkdir -p "$STAGE" "$ROOT/dist"
    cp "$BUILD_DIR/InstantMeshes" "$STAGE/"
    cp "$ROOT/docs/InstantMeshes_Documentation.pdf" "$STAGE/"
    cp "$ROOT/LICENSE.txt" "$STAGE/LICENSE.txt"
    cp "$ROOT/ext/xatlas/LICENSE" "$STAGE/LICENSE_xatlas.txt"
    cp "$ROOT/resources/fonts/OFL.txt" "$STAGE/OFL_Poppins.txt"
    cp "$ROOT/docs/README_Linux.txt" "$STAGE/README_Linux.txt"
    # files copied from a Windows drive (WSL) are all marked executable
    chmod 644 "$STAGE"/*
    chmod 755 "$STAGE" "$STAGE/InstantMeshes"
    tar -C "$BUILD_DIR/package" --owner=0 --group=0 -czf "$ROOT/dist/$NAME.tar.gz" "$NAME" \
        || fail "Impossible de creer le paquet."
    echo "[OK] Paquet : $ROOT/dist/$NAME.tar.gz"
fi
exit 0
