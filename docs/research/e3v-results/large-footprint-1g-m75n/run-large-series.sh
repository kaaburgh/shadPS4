#!/bin/bash
cd /root/Projects/shadps4/e4
export SHADPS4=$PWD/bin/shadps4-stack-up8317
O=ot-runs/large-1g; mkdir -p $O
B=SHADPS4_UMA_SHARED_BACKING=1
R64="pool_mib=1024 region_mib=64 rounds=3"; R4="pool_mib=1024 region_mib=4 rounds=3"
./run-large.sh $O mirror-r64-precise "$R64" precise
./run-large.sh $O mirror-r64-disabled "$R64" disabled
./run-large.sh $O e3-r64-precise-defbudget "$R64" precise $B
./run-large.sh $O e3-r64-precise "$R64" precise $B SHADPS4_UMA_DMABUF_BUDGET_MB=1536
./run-large.sh $O e3v-local-r64-precise "$R64" precise $B SHADPS4_UMA_E3V=local SHADPS4_UMA_DMABUF_BUDGET_MB=1536 SHADPS4_UMA_E3V_BUDGET_MB=1536
./run-large.sh $O e3v-only-c256-r64-precise "$R64" precise $B SHADPS4_UMA_E3V=local SHADPS4_UMA_E3V_ONLY=1 SHADPS4_UMA_DMABUF_CHUNK_MB=256 SHADPS4_UMA_E3V_BUDGET_MB=1536
./run-large.sh $O e3v-only-c256-r64-disabled "$R64" disabled $B SHADPS4_UMA_E3V=local SHADPS4_UMA_E3V_ONLY=1 SHADPS4_UMA_DMABUF_CHUNK_MB=256 SHADPS4_UMA_E3V_BUDGET_MB=1536
./run-large.sh $O mirror-r4-precise "$R4" precise
./run-large.sh $O e3-r4-precise "$R4" precise $B SHADPS4_UMA_DMABUF_BUDGET_MB=1536
./run-large.sh $O e3-r4-disabled "$R4" disabled $B SHADPS4_UMA_DMABUF_BUDGET_MB=1536
./run-large.sh $O e3v-local-r4-disabled "$R4" disabled $B SHADPS4_UMA_E3V=local SHADPS4_UMA_DMABUF_BUDGET_MB=1536 SHADPS4_UMA_E3V_BUDGET_MB=1536
echo DONE > $O/done
