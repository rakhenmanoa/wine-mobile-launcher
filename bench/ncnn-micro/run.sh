#!/bin/bash
# Mini-modèles ncnn : mêmes dimensions que vision_transformer (ViT-B/32, 145 jetons x 768).
# Usage : ./run.sh [boucles]   (benchncnn dans le PATH ; calcule CPU puis GPU pour chaque couche)
D="$(cd "$(dirname "$0")" && pwd)"
L="${1:-5}"
run() {   # nom  forme(s)
    local dev lab
    for dev in -1 0; do
        lab=GPU; [ "$dev" = -1 ] && lab=CPU
        printf '%-12s %s  ' "$1" "$lab"
        benchncnn "$L" 4 0 "$dev" 0 "param=$D/$1.param" "shape=$2" 2>&1 | grep -E 'min *=|failed|error|empty' | tail -1 | sed 's|.*param *||'
    done
}
run gemm_mlp1  '[768,145]'
run gemm_mlp2  '[3072,145]'
run gelu       '[3072,145]'
run layernorm  '[768,145]'
run mha        '[768,145],[768,145],[768,145]'
run conv_patch '[384,384,3]'
