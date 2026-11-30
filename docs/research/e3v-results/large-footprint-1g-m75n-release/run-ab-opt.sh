#!/bin/bash
# A/B of the -O0 and the Release (-O3, ThinLTO) build of the same commit (627841799 docs on
# edc40f0e code), interleaved run by run so that machine drift hits both alike.
set -u
cd /root/Projects/shadps4/e4
L=ot-runs/rel/ab
B=SHADPS4_UMA_SHARED_BACKING=1
BIG="SHADPS4_UMA_DMABUF_BUDGET_MB=1536 SHADPS4_UMA_E3V_BUDGET_MB=1536"
R64="pool_mib=1024 region_mib=64 rounds=3"; R4="pool_mib=1024 region_mib=4 rounds=3"
for rep in 1 2 3; do
    for opt in o0 rel; do
        if [ $opt = o0 ]; then export SHADPS4=$PWD/bin/shadps4-arena; else export SHADPS4=$PWD/bin/shadps4-arena-rel; fi
        ./run-large.sh $L $opt.mirror-r64-precise.$rep "$R64" precise
        ./run-large.sh $L $opt.e3-r4-disabled.$rep "$R4" disabled $B $BIG
        ./run-large.sh $L $opt.e3-r64-precise.$rep "$R64" precise $B $BIG
        ./run-large.sh $L $opt.e3v-local-r64-precise.$rep "$R64" precise $B SHADPS4_UMA_E3V=local $BIG
    done
done
echo "pool_mib=1024 region_mib=64 rounds=3" > open-test/out/uma_large_footprint/uma_large_footprint.cfg
echo DONE > $L/done
