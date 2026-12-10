#!/usr/bin/env bash
# bench-gpu.sh — benchmarks GPU reproductibles pour Adreno (freedreno / Turnip)
#
# Tests (les outils absents sont ignorés) :
#   vkpeak      calcul Vulkan (GFLOPS / GIOPS), un processus par scénario (VKPEAK_SCENARIOS)
#   clpeak      calcul + bande passante mémoire + transfert CPU<->GPU + latence (OpenCL / rusticl)
#   vkmark      scènes Vulkan
#   glmark2     scènes OpenGL
#   gfxmicro    vkbench (bench/vkbench) : fillrate, débit de textures, triangles/s, draw calls/s
#   xfermicro   vkbench -T xfer : écriture/lecture du CPU en mémoire GPU, soumissions/s, petites mises à jour
#   benchncnn   réseaux de neurones en Vulkan (ms par modèle)
#   memtest     memtest_vulkan (hors défaut : incompatible Turnip, maxStorageBufferRange de 128 Mo)
#   llama       llama.cpp backend Vulkan (tokens/s) — demande -m modele.gguf
#   sustained   vkpeak en boucle : chute de performance et de fréquence (bridage thermique)
#   app         une application mesurée avec MangoHud — demande -x "commande"
#
# Pendant chaque passe : fréquence GPU, température, puissance (batterie, débranche le
# chargeur), puis efficacité (score ou GFLOPS par watt). Médiane sur N passes.
#
# Option -H MS : relève le délai de détection de blocage GPU pendant la série (restauré ensuite).
# Chaque série enregistre ses métadonnées (noyau, pilote, Mesa, fréquences, profil d'énergie,
# variables d'environnement, date, commande...) dans meta.txt, et ses résultats dans
# l'historique global ~/gpu-bench/history.csv pour comparer plus tard.

set -u

RUNS=3
COOLDOWN=20
LABEL="$(date +%Y%m%d-%H%M%S)"
OUTROOT="${GPU_BENCH_DIR:-$HOME/gpu-bench}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ARGS="$*"
SCRIPT_VERSION="bench-gpu 3"
START_EPOCH="$(date +%s)"
SIZE="1920x1080"
TESTS="vkpeak,clpeak,vkmark,glmark2,gfxmicro,xfermicro,benchncnn,llama,sustained"
[ -n "${APP_CMD:-}" ] && TESTS="$TESTS,app"
VARIANTS=0
TIMEOUT=300
SUSTAIN_SEC=300
APP_SEC=60
MEMTEST_SEC=30
APP_CMD=""
LLAMA_MODEL="${LLAMA_MODEL:-}"
if [ -z "${BENCHNCNN_DIR:-}" ]; then
    for d in "$HOME/ncnn/benchmark" "$HOME/vkpeak/ncnn/benchmark"; do
        [ -d "$d" ] && { BENCHNCNN_DIR="$d"; break; }
    done
fi
BENCHNCNN_DIR="${BENCHNCNN_DIR:-$HOME/ncnn/benchmark}"
HANGCHECK_MS=""

usage() {
cat <<'E'
Usage :
  bench-gpu.sh [options]              lancer les tests
  bench-gpu.sh compare A B            comparer deux séries (A = avant, B = après) ;
                                      A et B : nom de série, dossier ou summary.csv ;
                                      affiche aussi ce qui a changé dans les métadonnées
  bench-gpu.sh history [REGEX]        évolution des mesures dont "config,outil,mesure"
                                      correspond à REGEX (ex. 'score|Gpix'), toutes séries

Options :
  -n N        passes par test (défaut 3)
  -c SEC      pause de refroidissement entre deux passes (défaut 20)
  -l LABEL    nom de la série, ex. "mesa-base" (défaut : date)
  -o DIR      dossier racine des résultats (défaut ~/gpu-bench)
  -s WxH      taille de rendu vkmark/glmark2 (défaut 1920x1080)
  -t LISTE    tests, séparés par des virgules
              (défaut : vkpeak,clpeak,vkmark,glmark2,gfxmicro,xfermicro,benchncnn,llama,sustained,app ; memtest en option)
  -v          ajoute les variantes GMEM et sysmem (tests graphiques seulement)
  -m FICHIER  modèle .gguf pour le test llama
  -x "CMD"    application à mesurer avec MangoHud (test "app"), ex. -x "cemu -g jeu.rpx"
  -d SEC      durée de mesure de l'application (défaut 60)
  -S SEC      durée du test soutenu (défaut 300)
  -H MS       règle le délai de détection de blocage du GPU (debugfs hangcheck_period_ms, sudo)
              pendant la série, puis le restaure ; sinon les calculs de plus de ~250 ms sont
              coupés par le noyau (benchncnn vision_transformer, vkpeak vec4...)
  -q          test rapide : 1 passe, sans pause, tests raccourcis (soutenu 30 s, clpeak 50 ms,
              benchncnn 2 boucles, llama court) ; série nommée "rapide-..." ; les mesures
              llama (pp128/tg32) ne se comparent pas à celles d'une série complète
  -h          aide

Variables : CLPEAK_DEVICES (défaut opencl:0,vulkan:0), CLPEAK_MAXMS (défaut 150), VKPEAK_SCENARIOS (défaut fp32-scalar,int32-scalar ; les scénarios vec4 provoquent
            un "gpu lockup" du noyau sur ce GPU), GPU_BENCH_DIR (dossier des résultats, défaut ~/gpu-bench), BENCHNCNN_DIR (dossier benchmark de ncnn, défaut ~/ncnn/benchmark ou ~/vkpeak/ncnn/benchmark),
            BAT_DIR (batterie à utiliser, défaut la première de type Battery),
            VKPEAK_DEV (indice du GPU, défaut 0), RUSTICL_ENABLE (défaut freedreno).
E
}

# ---------------------------------------------------------------- comparaison
resolve_series() {   # nom de série, dossier ou fichier -> chemin du summary.csv
    if [ -f "$1" ]; then echo "$1"
    elif [ -f "$1/summary.csv" ]; then echo "$1/summary.csv"
    elif [ -f "$OUTROOT/$1/summary.csv" ]; then echo "$OUTROOT/$1/summary.csv"
    else return 1; fi
}

compare() {
    local a b
    a="$(resolve_series "$1")" || { echo "Série introuvable : $1" >&2; exit 1; }
    b="$(resolve_series "$2")" || { echo "Série introuvable : $2" >&2; exit 1; }
    local ma mb
    ma="$(dirname "$a")/meta.txt"; mb="$(dirname "$b")/meta.txt"
    if [ -r "$ma" ] && [ -r "$mb" ]; then
        echo "=== Différences de contexte (avant -> après) ==="
        awk -F= 'NR==FNR { v=substr($0,index($0,"=")+1); A[$1]=v; next }
                 { v=substr($0,index($0,"=")+1); k=$1
                   if (k=="cmdline" || k=="date" || k=="label" || k=="duration_s" || k=="end_date" || k=="temp_gpu_end_C" || k=="loadavg") next
                   if ((k in A) && A[k]!=v) printf "%-22s %s  ->  %s\n", k, A[k], v }' "$ma" "$mb"
        echo
    fi
    awk -F, '
        FNR==1 { next }
        NR==FNR { A[$1","$2","$3]=$4; next }
        { k=$1","$2","$3; B[k]=$4; order[++n]=k }
        END {
            printf "%-64s %12s %12s %9s\n", "config,outil,mesure", "avant", "apres", "delta"
            for (i=1;i<=n;i++) {
                k=order[i]
                if (!(k in A)) continue
                d = (A[k]+0 != 0) ? (B[k]-A[k])/A[k]*100 : 0
                printf "%-64s %12.2f %12.2f %+8.1f%%\n", k, A[k], B[k], d
            }
        }' "$a" "$b"
    exit 0
}

history() {   # $1 = regex sur "config,outil,mesure"
    local h="$OUTROOT/history.csv" re="${1:-.}"
    [ -r "$h" ] || { echo "Pas d'historique ($h)" >&2; exit 1; }
    {
        echo "config,outil,mesure,date,serie,noyau,pilote,mediane"
        awk -F, -v re="$re" 'NR>1 && (($9","$10","$11) ~ re) { print $9","$10","$11","$1","$2","$3","$4","$12 }' "$h" \
            | sort -t, -k1,1 -k2,2 -k3,3 -k4,4
    } | if command -v column >/dev/null 2>&1; then column -s, -t; else cat; fi
    exit 0
}

case "${1:-}" in
    compare) [ $# -eq 3 ] || { echo "Usage : $0 compare A B" >&2; exit 1; }; compare "$2" "$3" ;;
    history) history "${2:-}" ;;
esac

QUICK=0; N_SET=0; C_SET=0; L_SET=0; S_SET=0
while getopts "n:c:l:o:s:t:vm:x:d:S:H:qh" opt; do
    case "$opt" in
        n) RUNS="$OPTARG"; N_SET=1 ;;
        c) COOLDOWN="$OPTARG"; C_SET=1 ;;
        l) LABEL="$OPTARG"; L_SET=1 ;;
        o) OUTROOT="$OPTARG" ;;
        s) SIZE="$OPTARG" ;;
        t) TESTS="$OPTARG" ;;
        v) VARIANTS=1 ;;
        m) LLAMA_MODEL="$OPTARG" ;;
        x) APP_CMD="$OPTARG"; case ",$TESTS," in *,app,*) ;; *) TESTS="$TESTS,app" ;; esac ;;
        d) APP_SEC="$OPTARG" ;;
        S) SUSTAIN_SEC="$OPTARG"; S_SET=1 ;;
        q) QUICK=1 ;;
        H) HANGCHECK_MS="$OPTARG" ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done

if [ "$QUICK" = 1 ]; then   # test rapide : une passe, pas de pause, tests raccourcis
    [ "$N_SET" = 0 ] && RUNS=1
    [ "$C_SET" = 0 ] && COOLDOWN=0
    [ "$S_SET" = 0 ] && SUSTAIN_SEC=30
    [ "$L_SET" = 0 ] && LABEL="rapide-$LABEL"
    CLPEAK_MAXMS="${CLPEAK_MAXMS:-50}"
    BENCHNCNN_LOOPS="${BENCHNCNN_LOOPS:-2}"
    LLAMA_ARGS="${LLAMA_ARGS:--p 128 -n 32 -r 1}"
fi
OUT="$OUTROOT/$LABEL"
mkdir -p "$OUT/raw" || { echo "Impossible de créer $OUT" >&2; exit 1; }
RESULTS="$OUT/results.csv"
echo "config,tool,metric,run,value" > "$RESULTS"

# Variables lues par run_tool (lancé dans un bash -c)
[ -z "$LLAMA_MODEL" ] && LLAMA_MODEL="$(ls "$HOME"/models/*.gguf 2>/dev/null | head -1)"
export BENCHNCNN_LOOPS="${BENCHNCNN_LOOPS:-8}" LLAMA_ARGS="${LLAMA_ARGS:--p 512 -n 128 -r 2}"
export SIZE APP_CMD APP_SEC LLAMA_MODEL BENCHNCNN_DIR SUSTAIN_SEC MEMTEST_SEC VKPEAK_DEV="${VKPEAK_DEV:-0}"
# Scénarios vkpeak, un processus chacun : un scénario qui plante le GPU n'empoisonne pas les autres
export VKPEAK_SCENARIOS="${VKPEAK_SCENARIOS:-fp32-scalar,int32-scalar}"
export RUSTICL_ENABLE="${RUSTICL_ENABLE:-freedreno}"
# clpeak : appareils (clpeak --list-devices) et durée max d'un calcul GPU (doit rester sous hangcheck_period_ms)
export CLPEAK_DEVICES="${CLPEAK_DEVICES:-opencl:0,vulkan:0}" CLPEAK_MAXMS="${CLPEAK_MAXMS:-150}"

# ------------------------------------------------------------------ capteurs
DEVFREQ="$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -n1)"
GPUTEMP=""
for z in /sys/class/thermal/thermal_zone*; do
    [ -r "$z/type" ] || continue
    if grep -qi 'gpu' "$z/type"; then GPUTEMP="$z/temp"; break; fi
done
BATDIR="${BAT_DIR:-}"
if [ -z "$BATDIR" ]; then
    for d in /sys/class/power_supply/*; do
        [ "$(cat "$d/type" 2>/dev/null)" = "Battery" ] && { BATDIR="$d"; break; }
    done
fi

read_freq() { [ -n "$DEVFREQ" ] && cat "$DEVFREQ/cur_freq" 2>/dev/null || echo 0; }
read_temp() { [ -n "$GPUTEMP" ] && cat "$GPUTEMP" 2>/dev/null || echo 0; }
read_power() {   # microwatts : courant x tension ; power_now seulement en repli
    [ -n "$BATDIR" ] || { echo 0; return; }
    local c v p
    c="$(cat "$BATDIR/current_now" 2>/dev/null || echo 0)"; c="${c#-}"
    v="$(cat "$BATDIR/voltage_now" 2>/dev/null || echo 0)"
    if [ "${c:-0}" -gt 0 ] && [ "${v:-0}" -gt 0 ]; then
        echo $(( c * v / 1000000 ))
    else
        p="$(cat "$BATDIR/power_now" 2>/dev/null || echo 0)"; echo "${p#-}"
    fi
}

SAMPLER_PID=""
start_sampler() {
    local f="$1"
    echo "ts,freq_hz,temp_mc,power_uw" > "$f"
    (
        while true; do
            echo "$(date +%s.%N),$(read_freq),$(read_temp),$(read_power)" >> "$f"
            sleep 0.5
        done
    ) &
    SAMPLER_PID=$!
}
stop_sampler() {
    [ -n "$SAMPLER_PID" ] && kill "$SAMPLER_PID" 2>/dev/null
    wait "$SAMPLER_PID" 2>/dev/null
    SAMPLER_PID=""
}
# Délai de détection de blocage du GPU (debugfs, root) : lecture, réglage temporaire, restauration
HC_GLOB="${HC_GLOB:-/sys/kernel/debug/dri/*/hangcheck_period_ms}"
HC_FILE=""; HC_OLD=""
if [ -n "$HANGCHECK_MS" ]; then
    HC_FILE="$(sudo sh -c "ls $HC_GLOB 2>/dev/null | head -n1")"
    if [ -n "$HC_FILE" ]; then
        HC_OLD="$(sudo cat "$HC_FILE" 2>/dev/null)"
        echo "$HANGCHECK_MS" | sudo tee "$HC_FILE" >/dev/null
        echo "hangcheck_period_ms : $HC_OLD -> $HANGCHECK_MS (restauré à la fin)"
    else
        echo "Attention : hangcheck_period_ms introuvable (debugfs monté ? sudo ?), option -H ignorée."
    fi
else
    HC_OLD="$(sudo -n sh -c "cat $HC_GLOB 2>/dev/null | head -n1" 2>/dev/null)"
fi
restore_hc() {
    [ -n "$HANGCHECK_MS" ] && [ -n "$HC_FILE" ] && [ -n "$HC_OLD" ] && echo "$HC_OLD" | sudo tee "$HC_FILE" >/dev/null
}
trap 'exit 130' INT TERM
trap 'stop_sampler; restore_hc' EXIT

# --------------------------------------------------------------- métadonnées
META="$OUT/meta.txt"
kv() { printf '%s=%s\n' "$1" "$(printf '%s' "$2" | tr '\n\r' '  ')" >> "$META"; }
: > "$META"
kv date "$(date -Is)"
kv label "$LABEL"
kv cmdline "$0 $ARGS"
kv script "$SCRIPT_VERSION $(git -C "$SCRIPT_DIR" rev-parse --short HEAD 2>/dev/null)"
kv host "$(hostname 2>/dev/null)"
kv modele "$(cat /proc/device-tree/model 2>/dev/null | tr -d '\0')"
kv os "$( . /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-}")"
kv noyau "$(uname -r)"
kv noyau_build "$(uname -v)"
kv arch "$(uname -m)"
kv noyau_cmdline "$(cat /proc/cmdline 2>/dev/null)"
VKSUM="$(vulkaninfo --summary 2>/dev/null)"
kv gpu_nom "$(printf '%s\n' "$VKSUM" | awk -F'= ' '/deviceName/ { print $2; exit }')"
kv vulkan_api "$(printf '%s\n' "$VKSUM" | awk -F'= ' '/apiVersion/ { print $2; exit }')"
kv pilote_nom "$(printf '%s\n' "$VKSUM" | awk -F'= ' '/driverName/ { print $2; exit }')"
kv pilote_info "$(printf '%s\n' "$VKSUM" | awk -F'= ' '/driverInfo/ { print $2; exit }')"
if command -v pacman >/dev/null 2>&1; then
    kv paquets "$(pacman -Q 2>/dev/null | grep -E '^(linux[a-z0-9-]*|mesa[a-z0-9-]*|vulkan-[a-z0-9-]+|libdrm|llvm-libs|kwin|qt6-base|ncnn|clpeak|mangohud|llama[a-z.-]*) ' | tr '\n' ';')"
fi
IDLE_W=""
if [ -n "$BATDIR" ]; then
    idle_sum=0
    for _ in 1 2 3 4 5 6; do idle_sum=$(( idle_sum + $(read_power) )); sleep 0.5; done
    IDLE_W="$(awk -v s="$idle_sum" 'BEGIN { if (s>0) printf "%.3f", s/6/1e6 }')"
fi
kv hangcheck_ms "${HANGCHECK_MS:-${HC_OLD:-inconnu}} (valeur d'origine : ${HC_OLD:-inconnue})"
kv puissance_repos_W "${IDLE_W:-inconnue}"
kv gpu_devfreq "${DEVFREQ:-introuvable}"
for f in governor min_freq max_freq cur_freq available_frequencies; do
    [ -n "$DEVFREQ" ] && kv "gpu_$f" "$(cat "$DEVFREQ/$f" 2>/dev/null)"
done
for p in /sys/devices/system/cpu/cpufreq/policy*; do
    [ -d "$p" ] && kv "cpu_$(basename "$p")" "$(cat "$p/scaling_governor" 2>/dev/null) $(cat "$p/scaling_min_freq" 2>/dev/null)-$(cat "$p/scaling_max_freq" 2>/dev/null)"
done
kv profil_energie "$(cat /sys/firmware/acpi/platform_profile 2>/dev/null || echo inconnu)"
kv batterie "${BATDIR:-introuvable} $(cat "$BATDIR/status" 2>/dev/null) $(cat "$BATDIR/capacity" 2>/dev/null)%"
kv temp_gpu_debut_C "$(awk -v t="$(read_temp)" 'BEGIN { printf "%.1f", t/1000 }')"
kv loadavg "$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null)"
kv env_mesa "$(env | grep -E '^(MESA|TU_|FD_|ZINK|RUSTICL|LIBGL|VK_|GALLIUM|MANGOHUD|DXVK|WINE)' | sort | tr '\n' ' ')"
kv parametres "passes=$RUNS pause=$COOLDOWN taille=$SIZE tests=$TESTS variantes=$VARIANTS soutenu=${SUSTAIN_SEC}s app=${APP_SEC}s"

# ----------------------------------------------------------------- analyseurs
# Chaque analyseur lit la sortie brute sur stdin et écrit des lignes "mesure valeur".

parse_vkpeak() {
    awk '$2=="=" && ($4=="GFLOPS" || $4=="GIOPS") && $3+0>0 { print $1"_"$4, $3 }'
}

parse_clpeak_json() {   # clpeak >= 3 : fichier JSON (-o) ; valeurs en unités brutes converties en G
    [ -r "$1" ] || return
    python3 - "$1" <<'PY'
import json, re, sys
d = json.load(open(sys.argv[1]))
def clean(x): return re.sub(r"[^A-Za-z0-9]+", "_", str(x)).strip("_")
for dev in d.get("devices", []):
    b = clean(dev.get("backend", "?")).lower()
    for t in dev.get("tests", []):
        u = t.get("unit", "")
        for m in t.get("metrics", []):
            v = m.get("value")
            if not isinstance(v, (int, float)):
                continue
            name = "%s_%s_%s" % (b, clean(t.get("id", "test")), clean(m.get("id", "m")))
            if u in ("FLOPS", "OPS", "IOPS"):
                print("%s_G%s %.6g" % (name, u, v / 1e9))
            elif u in ("B/s", "bytes/s", "Bps", "byte/s"):
                print("%s_GBps %.6g" % (name, v / 1e9))
            elif u == "s":
                print("%s_us %.6g" % (name, v * 1e6))
            elif u == "us":
                print("%s_us %.6g" % (name, v))
            else:
                print("%s_%s %.6g" % (name, clean(u) or "val", v))
PY
}

parse_fps() {
    awk '
        /FPS: *[0-9]+/ {
            line=$0; sub(/: *FPS:.*/,"",line); sub(/ *FPS:.*/,"",line)
            gsub(/[^A-Za-z0-9]+/,"_",line); gsub(/^_+|_+$/,"",line)
            match($0,/FPS: *[0-9.]+/); v=substr($0,RSTART,RLENGTH); sub(/FPS: */,"",v)
            print "fps_"line, v
        }
        /[Ss]core: *[0-9]+/ {
            match($0,/[Ss]core: *[0-9]+/); v=substr($0,RSTART,RLENGTH); sub(/[Ss]core: */,"",v)
            print "score", v
        }'
}

parse_vkbench() {
    awk '!/^#/ && NF==2 && $2+0==$2 { print $1, $2 }'
}

parse_benchncnn() {   # s'arrête à la première erreur Vulkan : après un "device lost", les valeurs sont fausses
    awk '/failed/ { bad=1; err++; next }
         !bad { for (i=1;i<=NF;i++) if ($i=="avg" && $(i+1)=="=") { print $1"_avg_ms", $(i+2); break } }
         END { if (err>0) print "erreurs_vulkan", err }'
}

parse_memtest() {
    awk '
        /written:/ && /checked:/ {
            line=$0; n=0
            while (match(line, /[0-9.]+ *G(i)?B\/sec/)) {
                s=substr(line,RSTART,RLENGTH); sub(/ *G.*/,"",s); v[++n]=s+0
                line=substr(line,RSTART+RLENGTH)
            }
            if (n>=2) { w+=v[1]; r+=v[2]; c++ }
        }
        END { if (c>0) { print "ecriture_Go_s", w/c; print "lecture_Go_s", r/c } }'
}

parse_llama() {
    awk -F'|' '{
        for (i=1;i<NF;i++) {
            t=$i; gsub(/[ \t]/,"",t)
            if (t ~ /^(pp|tg)[0-9]+$/) { split($(i+1),v," "); print t"_tok_s", v[1]; break }
        }
    }'
}

parse_sustained() {   # lignes "fp32-scalar = X GFLOPS" dans le temps
    awk '$2=="=" { a[++n]=$3 }
         END { if (n>0) {
             k=int(n/10); if (k<1) k=1
             for (i=1;i<=k;i++) d+=a[i]; d/=k
             for (i=n-k+1;i<=n;i++) f+=a[i]; f/=k
             print "fp32_debut_GFLOPS", d; print "fp32_fin_GFLOPS", f
             if (d>0) print "fp32_chute_pct", (1-f/d)*100
             print "iterations", n } }'
}

parse_trend() {       # évolution de la fréquence et de la température sur la durée
    awk -F, 'NR>1 { n++; fr[n]=$2; tp[n]=$3 }
             END { if (n>=4) {
                 k=int(n/10); if (k<1) k=1
                 for (i=1;i<=k;i++) { f0+=fr[i]; t0+=tp[i] }
                 for (i=n-k+1;i<=n;i++) { f1+=fr[i]; t1+=tp[i] }
                 if (f0>0) { print "gpu_freq_debut_MHz", f0/k/1e6; print "gpu_freq_fin_MHz", f1/k/1e6 }
                 if (t0>0) { print "gpu_temp_debut_C", t0/k/1000; print "gpu_temp_fin_C", t1/k/1000 } } }' "$1"
}

parse_mangohud() {    # $1 = dossier de sortie MangoHud
    local f
    f="$(ls -t "$1"/*.csv 2>/dev/null | grep -v summary | head -n1)"
    [ -n "$f" ] || return
    awk -F, 'hdr==0 && /^fps,/ { for (i=1;i<=NF;i++) if ($i=="frametime") c=i; hdr=1; next }
             hdr && c && $c+0>0 { print $c }' "$f" | sort -n | awk '
        { a[NR]=$1; s+=$1 }
        END {
            if (NR==0) exit
            avg=s/NR; print "fps_moy", 1000/avg
            n1=int(NR*0.01); if (n1<1) n1=1; s1=0; for (i=NR-n1+1;i<=NR;i++) s1+=a[i]; print "fps_1pct_bas", 1000/(s1/n1)
            n2=int(NR*0.001); if (n2<1) n2=1; s2=0; for (i=NR-n2+1;i<=NR;i++) s2+=a[i]; print "fps_01pct_bas", 1000/(s2/n2)
            print "frametime_moy_ms", avg; print "images", NR
        }'
}

parse_samples() {
    awk -F, 'NR>1 && $2>0 { f+=$2; n++; if ($2>mx) mx=$2; if ($3>tm) tm=$3 }
             NR>1 && $4>0 { p+=$4; np++ }
             END { if (n>0) { print "gpu_freq_moy_MHz", f/n/1e6; print "gpu_freq_max_MHz", mx/1e6 }
                   if (tm>0) print "gpu_temp_max_C", tm/1000
                   if (np>0) print "puissance_moy_W", p/np/1e6 }' "$1"
}

parser_for() {
    case "$1" in
        vkpeak) echo parse_vkpeak ;;
        vkmark|glmark2) echo parse_fps ;;
        gfxmicro|xfermicro) echo parse_vkbench ;;
        benchncnn) echo parse_benchncnn ;;
        memtest) echo parse_memtest ;;
        llama) echo parse_llama ;;
    esac
}

get_metrics() {   # outil, sortie brute, échantillons, dossier MangoHud
    case "$1" in
        app) parse_mangohud "$4" ;;
        clpeak) parse_clpeak_json "$4/clpeak.json" ;;
        sustained) parse_sustained < "$2"; parse_trend "$3" ;;
        *) "$(parser_for "$1")" < "$2" ;;
    esac
}

# -------------------------------------------------------------- commandes test
# glmark2 : variantes essayées selon la session (Wayland, X11, sinon DRM direct sur TTY)
GL_BINS=""
_gl_add() { local c; for c in "$@"; do command -v "$c" >/dev/null 2>&1 && GL_BINS="$GL_BINS $c"; done; }
[ -n "${WAYLAND_DISPLAY:-}" ] && _gl_add glmark2-es2-wayland glmark2-wayland
[ -n "${DISPLAY:-}" ] && _gl_add glmark2-es2 glmark2
_gl_add glmark2-es2-drm glmark2-drm
export GL_BINS

have_tool() {   # écrit la raison sur stdout si absent
    case "$1" in
        vkpeak|sustained)
            command -v vkpeak >/dev/null 2>&1 || { echo "vkpeak absent"; return 1; } ;;
        clpeak)
            command -v clpeak >/dev/null 2>&1 || { echo "clpeak absent"; return 1; }
            command -v python3 >/dev/null 2>&1 || { echo "python3 absent (lecture du JSON de clpeak)"; return 1; } ;;
        vkmark)  command -v vkmark >/dev/null 2>&1 || { echo "vkmark absent"; return 1; } ;;
        glmark2) [ -n "$GL_BINS" ] || { echo "glmark2 absent"; return 1; } ;;
        gfxmicro|xfermicro)
            find_vkbench || { echo "vkbench absent (make -C bench/vkbench : gcc, vulkan-headers, vulkan-icd-loader, voir $OUT/vkbench_build.log)"; return 1; }
            export VKBENCH_BIN ;;
        benchncnn)
            command -v benchncnn >/dev/null 2>&1 || { echo "benchncnn absent"; return 1; }
            [ -d "$BENCHNCNN_DIR" ] || { echo "dossier $BENCHNCNN_DIR introuvable (variable BENCHNCNN_DIR)"; return 1; } ;;
        memtest) command -v memtest_vulkan >/dev/null 2>&1 || { echo "memtest_vulkan absent"; return 1; } ;;
        llama)
            command -v llama-bench >/dev/null 2>&1 || { echo "llama-bench absent"; return 1; }
            [ -f "$LLAMA_MODEL" ] || { echo "pas de modèle (option -m ou fichier ~/models/*.gguf)"; return 1; } ;;
        app)
            command -v mangohud >/dev/null 2>&1 || { echo "mangohud absent (optionnel : test app ignoré)"; return 1; }
            [ -n "$APP_CMD" ] || { echo "pas de commande (option -x)"; return 1; } ;;
        *) echo "test inconnu"; return 1 ;;
    esac
    return 0
}

run_tool() {   # écrit sur stdout ; variables lues dans l'environnement
    case "$1" in
        vkpeak)
            local sc
            for sc in ${VKPEAK_SCENARIOS//,/ }; do vkpeak "$VKPEAK_DEV" "$sc" 2>&1 | grep -v '^MESA'; done ;;
        clpeak)  clpeak --devices "$CLPEAK_DEVICES" --compute --bandwidth --latency \
                        --max-time-gpu "$CLPEAK_MAXMS" -o "$MH_DIR/clpeak.json" ;;
        vkmark)
            # sans affichage (TTY) : surface headless ; sinon plusieurs modes de présentation
            local a o ok=1
            for a in "--winsys headless" "--winsys headless -p immediate" "--winsys display -p fifo" "-p immediate" "-p fifo"; do
                echo "### vkmark $a"
                o="$(vkmark $a -s "$SIZE" 2>&1)"; echo "$o"
                if printf '%s\n' "$o" | grep -q 'vkmark Score'; then ok=0; break; fi
            done
            return $ok ;;
        glmark2)
            local b opt o ok=1
            for b in $GL_BINS; do
                for opt in "--off-screen" ""; do
                    echo "### $b $opt"
                    o="$("$b" $opt -s "$SIZE" 2>&1)"; echo "$o"
                    if printf '%s\n' "$o" | grep -qi 'score: *[0-9]'; then ok=0; break 2; fi
                done
            done
            return $ok ;;
        gfxmicro) "$VKBENCH_BIN" -d "$VKPEAK_DEV" -s "$SIZE" -t 1 ;;
        xfermicro) "$VKBENCH_BIN" -d "$VKPEAK_DEV" -T xfer -t 1 ;;
        benchncnn) cd "$BENCHNCNN_DIR" && benchncnn "$BENCHNCNN_LOOPS" 4 0 "$VKPEAK_DEV" 0 ;;
        memtest) timeout "$MEMTEST_SEC" memtest_vulkan ;;
        llama)   llama-bench -m "$LLAMA_MODEL" -ngl 99 $LLAMA_ARGS ;;
        sustained)
            local end=$((SECONDS + SUSTAIN_SEC))
            while [ "$SECONDS" -lt "$end" ]; do vkpeak "$VKPEAK_DEV" fp32-scalar 2>/dev/null | grep 'fp32-scalar'; done ;;
        app)     MANGOHUD_CONFIG="output_folder=$MH_DIR,autostart_log=2,log_duration=$APP_SEC,log_interval=0" \
                 mangohud bash -c "$APP_CMD" ;;
    esac
}

VKBENCH_BIN=""
find_vkbench() {
    local c
    # recompile si les sources ont changé (make ne fait rien si le binaire est à jour)
    if [ -f "$SCRIPT_DIR/vkbench/Makefile" ] && command -v make >/dev/null 2>&1 && command -v cc >/dev/null 2>&1; then
        make -C "$SCRIPT_DIR/vkbench" >"$OUT/vkbench_build.log" 2>&1
    fi
    for c in "$SCRIPT_DIR/vkbench/vkbench" "$(command -v vkbench 2>/dev/null)"; do
        [ -n "$c" ] && [ -x "$c" ] && { VKBENCH_BIN="$c"; return 0; }
    done
    if [ -f "$SCRIPT_DIR/vkbench/Makefile" ] && command -v make >/dev/null 2>&1 && command -v cc >/dev/null 2>&1; then
        echo "Compilation de vkbench ..." >&2
        if make -C "$SCRIPT_DIR/vkbench" >"$OUT/vkbench_build.log" 2>&1 && [ -x "$SCRIPT_DIR/vkbench/vkbench" ]; then
            VKBENCH_BIN="$SCRIPT_DIR/vkbench/vkbench"; return 0
        fi
    fi
    return 1
}

is_graphics() { case "$1" in vkmark|glmark2|gfxmicro|app) return 0 ;; *) return 1 ;; esac; }

# Configs : nom|variables d'environnement
CONFIGS=("default|")
if [ "$VARIANTS" -eq 1 ]; then
    CONFIGS+=("gmem|TU_DEBUG=gmem FD_MESA_DEBUG=gmem" "sysmem|TU_DEBUG=sysmem FD_MESA_DEBUG=nogmem")
fi

# ----------------------------------------------------------------- exécution
IFS=',' read -r -a TLIST <<< "$TESTS"

echo "Série : $LABEL  ->  $OUT"
echo "Passes : $RUNS, pause : ${COOLDOWN}s, taille : $SIZE"
[ -z "$DEVFREQ" ] && echo "Attention : devfreq GPU introuvable, pas de relevé de fréquence."
[ -z "$GPUTEMP" ] && echo "Attention : capteur de température GPU introuvable."
if [ -z "$BATDIR" ]; then
    echo "Attention : batterie introuvable, pas de mesure de puissance."
elif [ "$(cat "$BATDIR/status" 2>/dev/null)" != "Discharging" ]; then
    echo "Attention : la batterie ne se décharge pas (chargeur branché ?). La puissance mesurée sera faussée."
fi

for cfg in "${CONFIGS[@]}"; do
    cname="${cfg%%|*}"; cenv="${cfg#*|}"
    for t in "${TLIST[@]}"; do
        if [ "$cname" != "default" ] && ! is_graphics "$t"; then continue; fi
        if ! reason="$(have_tool "$t")"; then
            echo "[$cname] $t : ignoré ($reason)"
            continue
        fi
        case "$t" in gfxmicro|xfermicro) find_vkbench; export VKBENCH_BIN ;; esac
        nruns=$RUNS; tmo=$TIMEOUT
        case "$t" in
            sustained) nruns=1; tmo=$((SUSTAIN_SEC + 120)) ;;
            app)       tmo=$((APP_SEC + 30)) ;;
            memtest)   tmo=$((MEMTEST_SEC + 15)) ;;
            llama)     tmo=900 ;;
        esac
        for ((i=1; i<=nruns; i++)); do
            raw="$OUT/raw/${cname}_${t}_run${i}.txt"
            samples="$OUT/raw/${cname}_${t}_run${i}_samples.csv"
            MH_DIR="$OUT/raw/mangohud_${cname}_run${i}"; mkdir -p "$MH_DIR"; export MH_DIR
            echo "[$cname] $t, passe $i/$nruns ..."
            start_sampler "$samples"
            # shellcheck disable=SC2086
            env $cenv timeout "$tmo" bash -c "$(declare -f run_tool); run_tool $t" > "$raw" 2>&1
            rc=$?
            stop_sampler
            if [ $rc -ne 0 ] && ! { [ $rc -eq 124 ] && { [ "$t" = memtest ] || [ "$t" = app ]; }; }; then
                echo "   code retour $rc (voir $raw)"
            fi
            metrics="$(get_metrics "$t" "$raw" "$samples" "$MH_DIR"; parse_samples "$samples")"
            power="$(printf '%s\n' "$metrics" | awk '$1=="puissance_moy_W" { print $2 }')"
            eff=""
            net=""
            if [ -n "$power" ] && [ -n "$IDLE_W" ]; then
                net="$(awk -v p="$power" -v i="$IDLE_W" 'BEGIN { d=p-i; if (d>=0.3) printf "%.3f", d }')"
            fi
            if [ -n "$net" ]; then metrics="$metrics"$'\n'"puissance_nette_W $net"; fi
            div="$power"
            if [ -n "$IDLE_W" ]; then
                # repos connu : efficacité seulement sur la puissance nette ; puissance sous le repos = mesure invalide
                div="$net"
                if [ -n "$power" ] && awk -v p="$power" -v i="$IDLE_W" 'BEGIN { exit !(p < i) }'; then
                    metrics="$metrics"$'\n'"puissance_sous_repos 1"
                fi
            fi
            if [ -n "$div" ]; then
                eff="$(printf '%s\n' "$metrics" | awk -v p="$div" \
                    'p>0 && ($1=="score" || $1=="fps_moy" || $1 ~ /(GFLOPS|GIOPS|_s$)/) { print $1"_par_W", $2/p }')"
            fi
            printf '%s\n%s\n' "$metrics" "$eff" | while read -r metric value; do
                [ -n "$metric" ] && [ -n "$value" ] && echo "$cname,$t,$metric,$i,$value" >> "$RESULTS"
            done
            [ "$i" -lt "$nruns" ] && sleep "$COOLDOWN"
        done
        sleep "$COOLDOWN"
    done
done

# ------------------------------------------------------------------- synthèse
SUMMARY="$OUT/summary.csv"
echo "config,tool,metric,median,min,max,runs" > "$SUMMARY"
awk -F, '
    NR==1 { next }
    { k=$1","$2","$3; n[k]++; v[k,n[k]]=$5 }
    END {
        for (k in n) {
            m=n[k]
            for (i=1;i<=m;i++) a[i]=v[k,i]+0
            for (i=2;i<=m;i++) { x=a[i]; j=i-1; while (j>0 && a[j]>x) { a[j+1]=a[j]; j-- } a[j+1]=x }
            med = (m%2) ? a[(m+1)/2] : (a[m/2]+a[m/2+1])/2
            printf "%s,%.3f,%.3f,%.3f,%d\n", k, med, a[1], a[m], m
        }
    }' "$RESULTS" | sort >> "$SUMMARY"

# ------------------------------------------------------- fin de série + historique
kv end_date "$(date -Is)"
kv duration_s "$(( $(date +%s) - START_EPOCH ))"
kv temp_gpu_end_C "$(awk -v t="$(read_temp)" 'BEGIN { printf "%.1f", t/1000 }')"

metaval() { grep -m1 "^$1=" "$META" | cut -d= -f2- | tr ',' ';'; }
HIST="$OUTROOT/history.csv"
[ -s "$HIST" ] || echo "date,serie,noyau,pilote,gpu,gov_gpu,freq_max_gpu,profil,config,tool,metric,median,min,max,runs,dossier" > "$HIST"
prefix="$(metaval date),$(metaval label),$(metaval noyau),$(metaval pilote_info),$(metaval gpu_nom),$(metaval gpu_governor),$(metaval gpu_max_freq),$(metaval profil_energie)"
tail -n +2 "$SUMMARY" | sed "s|^|$prefix,|; s|\$|,$OUT|" >> "$HIST"

echo
echo "=== Synthèse (médiane) ==="
if command -v column >/dev/null 2>&1; then
    column -s, -t "$SUMMARY"
else
    cat "$SUMMARY"
fi
echo
echo "Résultats : $SUMMARY"
echo "Contexte    : $META"
echo "Historique  : $HIST   (consulter : $0 history REGEX)"
echo "Comparer avec une autre série : $0 compare AVANT $LABEL"
