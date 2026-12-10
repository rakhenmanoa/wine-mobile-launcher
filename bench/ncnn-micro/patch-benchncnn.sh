#!/bin/bash
# Ajoute à benchncnn des variables d'environnement pour changer les options ncnn, puis recompile et installe.
#   NCNN_FP16=0|1  (packed+storage+arithmetic)   NCNN_FP16ARITH=0|1   NCNN_LOCALMEM=0|1
#   NCNN_COOPMAT=0|1   NCNN_SUBGROUP=0|1   NCNN_TENSOR=0|1
# Usage : ./patch-benchncnn.sh [dossier ncnn]   (défaut ~/vkpeak/ncnn)
set -e
N="${1:-$HOME/vkpeak/ncnn}"
F="$N/benchmark/benchncnn.cpp"
[ -f "$F" ] || { echo "introuvable : $F" >&2; exit 1; }
if ! grep -q NCNN_FP16ARITH "$F"; then
    sed -i '/opt.use_packing_layout = true;/a\
    { const char* e; if ((e = getenv("NCNN_FP16"))) opt.use_fp16_packed = opt.use_fp16_storage = opt.use_fp16_arithmetic = atoi(e) != 0;\
      if ((e = getenv("NCNN_FP16ARITH"))) opt.use_fp16_arithmetic = atoi(e) != 0;\
      if ((e = getenv("NCNN_LOCALMEM"))) opt.use_shader_local_memory = atoi(e) != 0;\
      if ((e = getenv("NCNN_COOPMAT"))) opt.use_cooperative_matrix = atoi(e) != 0;\
      if ((e = getenv("NCNN_SUBGROUP"))) opt.use_subgroup_ops = atoi(e) != 0;\
      if ((e = getenv("NCNN_TENSOR"))) opt.use_tensor_storage = atoi(e) != 0; }' "$F"
    sed -i '1i #include <stdlib.h>' "$F"
    echo "benchncnn.cpp modifié"
fi
cmake --build "$N/build" --target benchncnn -j6
sudo install -m755 "$N/build/benchmark/benchncnn" /usr/local/bin/benchncnn
echo "benchncnn installé"
