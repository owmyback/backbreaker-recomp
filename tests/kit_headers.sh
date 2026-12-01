#!/bin/sh
# The runtime kit's headers have to stand alone. The installer compiles the game on the player's
# machine against the kit, which holds the headers CMakeLists.txt installs under include/ and
# nothing else of runtime/. A kit header that includes another runtime header builds fine here,
# in CI and in every developer build, and fails on every player's machine: v0.4.2's first draft
# did, with "'../log.h' file not found" from kernel/import_support.h.
#
# This lays the installed headers out as the kit does, in an empty folder, and compiles what the
# installer compiles against them: the import glue (as tools/gen_imports.py writes it) and a
# recompiled function with an indirect call. No game files.
#
#   tests/kit_headers.sh [<XenonRecomp checkout>]     (default: third_party/XenonRecomp)
set -eu
cd "$(dirname "$0")/.."
X=${1:-third_party/XenonRecomp}
kit=$(mktemp -d)
trap 'rm -rf "$kit"' EXIT

# install(FILES runtime/a.h runtime/b.h DESTINATION include[/sub] COMPONENT runtime)
count=0
grep -E '^install\(FILES runtime/.* DESTINATION include[A-Za-z/]* ' CMakeLists.txt >"$kit/rules"
while read -r line; do
    dest=$(printf '%s\n' "$line" | sed -E 's/.* DESTINATION (include[A-Za-z\/]*) .*/\1/')
    files=$(printf '%s\n' "$line" | sed -E 's/^install\(FILES (.*) DESTINATION .*/\1/')
    mkdir -p "$kit/$dest"
    for f in $files; do
        cp "$f" "$kit/$dest/"
        count=$((count + 1))
    done
done <"$kit/rules"
[ "$count" -ge 3 ] || { echo "kit_headers: found only $count installed headers in CMakeLists.txt" >&2; exit 1; }

cat >"$kit/glue.cpp" <<'GLUE'
#include "kernel/import_support.h"

PPC_WEAK_IMPORT(DbgPrint)
PPC_WEAK_IMPORT(NtReadFile)
const ImportFunction g_importFunctions[] = { { 0x82000000, "DbgPrint" }, { 0, nullptr } };
GLUE
cat >"$kit/ppc.cpp" <<'PPC'
#include <ppc_config.h>
#include <ppc_context.h>

PPC_FUNC(sub_82150000)
{
    ctx.lr = 0x82150004;
    PPC_CALL_INDIRECT_FUNC(ctx.ctr.u32);
    PPC_MM_STORE_U32(ctx.r3.u32, ctx.r4.u32);
}
PPC

common="-std=c++20 -march=x86-64-v3 -fsyntax-only -I tests/ppc_config_stub -I $X/XenonUtils -I $X/thirdparty/simde"
# shellcheck disable=SC2086 # $common is a list of arguments
clang++ $common -I "$kit/include" "$kit/glue.cpp"
# shellcheck disable=SC2086
clang++ $common -include "$kit/include/ppc_hooks.h" "$kit/ppc.cpp"
echo "kit headers: $count headers stand alone (the import glue and a recompiled function compile against them)"
