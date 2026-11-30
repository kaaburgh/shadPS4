#!/bin/bash
# Build shadPS4 like the upstream Linux CI (Release = -O3, ThinLTO via IPO, clang-19,
# -march=x86-64-v3 from CMakeLists; lld instead of mold, which is not installed) and repeat the
# 1 GiB series and the open-test matrix on those binaries.
#   ./run-release-all.sh            (run in the background; progress in ot-runs/rel/status)
set -u
d=/root/Projects/shadps4/e4
cd "$d"
O=$d/ot-runs/rel; mkdir -p "$O"
st() { echo "$(date '+%F %T') $*" | tee -a "$O/status"; }

wt=$d/rel-wt
[ -d "$wt" ] || git -C "$d/shadPS4" worktree add --detach "$wt" research/uma-physical-arena-up8317 >/dev/null
export TMPDIR=$d/tmp CCACHE_DIR=/root/Projects/shadps4/e1c-wd-order/ccache CCACHE_BASEDIR=$wt CCACHE_MAXSIZE=20G
mkdir -p "$TMPDIR" "$d/thinlto-cache"

# Memory log for the whole build (the LTO link is the risky part on this 5.7 GiB machine).
( while true; do echo "$(date +%T) $(awk '/MemAvailable/{a=$2}/SwapFree/{s=$2}END{print int(a/1024), int(s/1024)}' /proc/meminfo)"; sleep 5; done ) > "$O/build-mem.log" &
memlog=$!
trap 'kill $memlog 2>/dev/null' EXIT

# build REF NAME: builds REF in build-rel (IPO on; falls back to build-rel-nolto) -> bin/shadps4-NAME
build() {
    local ref=$1 name=$2 sha bdir ipo
    git -C "$wt" checkout -q --detach "$ref" && git -C "$wt" submodule update -q --init --recursive
    sha=$(git -C "$wt" rev-parse HEAD)
    for ipo in ON OFF; do
        bdir=$d/build-rel; [ $ipo = OFF ] && bdir=$d/build-rel-nolto
        st "build $name $sha ipo=$ipo"
        cmake -S "$wt" -B "$bdir" -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE=$ipo \
            -DCMAKE_C_COMPILER=clang-19 -DCMAKE_CXX_COMPILER=clang++-19 \
            -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld -Wl,--thinlto-jobs=2 -Wl,--thinlto-cache-dir=$d/thinlto-cache" \
            -DCMAKE_SHARED_LINKER_FLAGS="-fuse-ld=lld" -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
            -DUMA_E0_SOURCE_SHA="$sha" \
            -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
            -DENABLE_UPDATER=OFF -DENABLE_DISCORD_RPC=OFF \
            -DCMAKE_JOB_POOLS=link=1 -DCMAKE_JOB_POOL_LINK=link > "$O/cmake-$name-$ipo.log" 2>&1 || { st "cmake failed"; continue; }
        local t0=$(date +%s)
        if nice cmake --build "$bdir" --target shadps4 --parallel 3 > "$O/build-$name-$ipo.log" 2>&1; then
            cp "$bdir/shadps4" "$d/bin/shadps4-$name"
            echo "$sha ipo=$ipo" > "$d/bin/shadps4-$name.commit"
            grep -E "CMAKE_(CXX|C)_FLAGS_RELEASE:|INTERPROCEDURAL" "$bdir/CMakeCache.txt" >> "$d/bin/shadps4-$name.commit"
            st "built $name in $(( $(date +%s) - t0 )) s (ipo=$ipo)"
            return 0
        fi
        st "build $name ipo=$ipo FAILED after $(( $(date +%s) - t0 )) s (see build-$name-$ipo.log)"
    done
    return 1
}

build research/uma-physical-arena-up8317 arena-rel || { st "STOP: arena build failed"; exit 1; }
build research/uma-stack-up8317 stack-rel || st "stack-rel build failed, continuing"
kill $memlog 2>/dev/null

# 1 GiB series, 3 repeats, interleaved so that drift on this shared machine spreads over configs.
B=SHADPS4_UMA_SHARED_BACKING=1
BIG="SHADPS4_UMA_DMABUF_BUDGET_MB=1536 SHADPS4_UMA_E3V_BUDGET_MB=1536"
R64="pool_mib=1024 region_mib=64 rounds=3"; R4="pool_mib=1024 region_mib=4 rounds=3"
L=$O/large
for rep in 1 2 3; do
    st "large series arena-rel rep $rep"
    export SHADPS4=$d/bin/shadps4-arena-rel
    ./run-large.sh $L arena.mirror-r64-precise.$rep "$R64" precise
    ./run-large.sh $L arena.mirror-r4-precise.$rep "$R4" precise
    ./run-large.sh $L arena.e3-r64-precise-defbudget.$rep "$R64" precise $B
    ./run-large.sh $L arena.e3-r64-precise.$rep "$R64" precise $B $BIG
    ./run-large.sh $L arena.e3-r64-disabled.$rep "$R64" disabled $B $BIG
    ./run-large.sh $L arena.e3v-local-r64-precise.$rep "$R64" precise $B SHADPS4_UMA_E3V=local $BIG
    ./run-large.sh $L arena.e3v-local-r64-disabled.$rep "$R64" disabled $B SHADPS4_UMA_E3V=local $BIG
    ./run-large.sh $L arena.e3-r4-precise.$rep "$R4" precise $B $BIG
    ./run-large.sh $L arena.e3-r4-disabled.$rep "$R4" disabled $B $BIG
    ./run-large.sh $L arena.e3v-local-r4-precise.$rep "$R4" precise $B SHADPS4_UMA_E3V=local $BIG
    ./run-large.sh $L arena.e3v-local-r4-disabled.$rep "$R4" disabled $B SHADPS4_UMA_E3V=local $BIG
    ./run-large.sh $L arena.e3v-export-r4-disabled.$rep "$R4" disabled $B SHADPS4_UMA_E3V=export $BIG
    if [ -x "$d/bin/shadps4-stack-rel" ]; then
        export SHADPS4=$d/bin/shadps4-stack-rel
        ./run-large.sh $L stack.e3-r64-precise.$rep "$R64" precise $B $BIG
        ./run-large.sh $L stack.e3-r4-disabled.$rep "$R4" disabled $B $BIG
        ./run-large.sh $L stack.e3v-local-r4-disabled.$rep "$R4" disabled $B SHADPS4_UMA_E3V=local $BIG
        [ $rep = 1 ] && ./run-large.sh $L stack.e3v-local-r64-precise.$rep "$R64" precise $B SHADPS4_UMA_E3V=local $BIG
    fi
done
echo "pool_mib=1024 region_mib=64 rounds=3" > "$d/open-test/out/uma_large_footprint/uma_large_footprint.cfg"

st "open-test matrix arena-rel"
SHADPS4=$d/bin/shadps4-arena-rel OUT=$O/matrix TESTS="$(awk '{print $1}' ot-runs/arena-matrix/summary.txt | sort -u | tr '\n' ' ')" \
    ./run-opentest-matrix.sh > /dev/null

# Fork PRs on top of the stack, mirror/Precise like ot-runs/stack-prs.
if build test/stack-with-prs stack-prs-rel; then
    st "open-test stack-prs-rel"
    SHADPS4=$d/bin/shadps4-stack-prs-rel OUT=$O/stack-prs CONFIGS=mirror MODES=precise \
        TESTS="$(awk '{print $1}' ot-runs/stack-prs/summary.txt | sort -u | tr '\n' ' ')" ./run-opentest-matrix.sh > /dev/null
fi
st DONE
