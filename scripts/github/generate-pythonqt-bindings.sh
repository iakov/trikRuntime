#!/usr/bin/env bash
# Build and run the PythonQt wrapper generator for Qt6
# Usage: ./generate-pythonqt-bindings.sh /path/to/Qt/root /path/to/PythonQt /path/to/build

set -euxo pipefail

QT_ROOT="$1"
PYTHONQT_SRC="$2"
BUILD_DIR="$3"

cd "${PYTHONQT_SRC}"
qmake6 CONFIG+=generator_only CONFIG+=release PYTHON_VERSION=3.14 PYTHON_DIR=/usr
make -j$(nproc)
./generator/pythonqt_generator qtscript_masterinclude.h build_all.txt

echo "PythonQt bindings generated for Qt $(qmake6 -query QT_VERSION)"