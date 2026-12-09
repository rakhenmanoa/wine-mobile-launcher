#!/usr/bin/env bash
# bench-gpu.sh — benchmarks GPU reproductibles pour Adreno (freedreno / Turnip)
#
# Regroupe : vkpeak (calcul Vulkan), clpeak (calcul + bande passante OpenCL/rusticl),
#            vkmark (Vulkan), glmark2 (OpenGL), avec relevé de la fréquence et de la
#            température du GPU pendant chaque test, médiane sur N passes, et
#            comparaison avant/après.
#
# Usage :
#   ./bench-gpu.sh [options]            lancer les tests
#   ./bench-gpu.sh compare A.csv B.csv  comparer deux summary.csv (A = avant, B = après)
#
# Options :
#   -n N        nombre de passes par test (défaut 3)
#   -c SEC      pause de refroidissement entre deux passes (défaut 20)
#   -l LABEL    nom de la série (défaut : date), ex. "mesa-26.0-base"
#   -o DIR      dossier racine des résultats (défaut ~/gpu-bench)
#   -s WxH      taille de rendu vkmark/glmark2 (défaut 1920x1080)
#   -t LISTE    tests à lancer, séparés par des virgules (défaut : vkpeak,clpeak,vkmark,glmark2)
#   -v          ajoute les variantes GMEM et sysmem (TU_DEBUG / FD_MESA_DEBUG)
#   -h          aide

set -u

RUNS=3
COOLDOWN=20
LABEL="$(date +%Y%m%d-%H%M%S)"
OUTROOT="$HOME/gpu-bench"
SIZE="1920x1080"
TESTS="vkpeak,clpeak,vkmark,glmark2"
VARIANTS=0
TIMEOUT=300

usage() { sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; }

# ---------------------------------------------------------------- comparaison
compare() {
    local a="$1" b="$2"
    [ -r "$a" ] && [ -r "$b" ] || { echo "Fichiers illisibles : $a / $b" >&2; exit 1; }
    awk -F, '
        FNR==1 { next }
        NR==FNR { A[$1","$2","$3]=$4; next }
        { k=$1","$2","$3; B[k]=$4; if (!(k in A)) order[++n]=k; else order[++n]=k }
        END {
            printf "%-60s %12s %12s %9s\n", "config,outil,mesure", "avant", "apres", "delta"
            for (i=1;i<=n;i++) {
                k=order[i]
                if (!(k in A)) continue
                d = (A[k]+0 != 0) ? (B[k]-A[k])/A[k]*100 : 0
                printf "%-60s %12.2f %12.2f %+8.1f%%\n", k, A[k], B[k], d
            }
        }' "$a" "$b"
    exit 0
}

if [ "${1:-}" = "compare" ]; then
    [ $# -eq 3 ] || { echo "Usage : $0 compare A.csv B.csv" >&2; exit 1; }
    compare "$2" "$3"
fi

while getopts "n:c:l:o:s:t:vh" opt; do
    case "$opt" in
        n) RUNS="$OPTARG" ;;
        c) COOLDOWN="$OPTARG" ;;
        l) LABEL="$OPTARG" ;;
        o) OUTROOT="$OPTARG" ;;
        s) SIZE="$OPTARG" ;;
        t) TESTS="$OPTARG" ;;
        v) VARIANTS=1 ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done

OUT="$OUTROOT/$LABEL"
mkdir -p "$OUT/raw" || { echo "Impossible de créer $OUT" >&2; exit 1; }
RESULTS="$OUT/results.csv"
echo "config,tool,metric,run,value" > "$RESULTS"

# ------------------------------------------------------------------ capteurs
DEVFREQ="$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -n1)"
GPUTEMP=""
for z in /sys/class/thermal/thermal_zone*; do
    [ -r "$z/type" ] || continue
    if grep -qi 'gpu' "$z/type"; then GPUTEMP="$z/temp"; break; fi
done

read_freq() { [ -n "$DEVFREQ" ] && cat "$DEVFREQ/cur_freq" 2>/dev/null || echo 0; }
read_temp() { [ -n "$GPUTEMP" ] && cat "$GPUTEMP" 2>/dev/null || echo 0; }

SAMPLER_PID=""
start_sampler() {
    local f="$1"
    echo "ts,freq_hz,temp_mc" > "$f"
    (
        while true; do
            echo "$(date +%s.%N),$(read_freq),$(read_temp)" >> "$f"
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
trap 'stop_sampler; exit 130' INT TERM

# --------------------------------------------------------------- infos système
{
    echo "date: $(date -Is)"
    echo "label: $LABEL"
    echo "noyau: $(uname -r)"
    echo "--- vulkan"
    vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|driverName|driverInfo|apiVersion' | sort -u
    echo "--- devfreq GPU: ${DEVFREQ:-introuvable}"
    for f in governor min_freq max_freq cur_freq available_frequencies; do
        [ -n "$DEVFREQ" ] && echo "$f: $(cat "$DEVFREQ/$f" 2>/dev/null)"
    done
    echo "--- capteur température GPU: ${GPUTEMP:-introuvable}"
    echo "--- profil d'énergie: $(cat /sys/firmware/acpi/platform_profile 2>/dev/null || echo inconnu)"
    echo "--- variables d'environnement Mesa"
    env | grep -E '^(MESA|TU_|FD_|ZINK|RUSTICL|LIBGL|VK_|GALLIUM)' | sort
} > "$OUT/info.txt"

# ----------------------------------------------------------------- analyseurs
# Chaque analyseur lit la sortie brute sur stdin et écrit des lignes "mesure valeur".

parse_vkpeak() {
    awk '$2=="=" && ($4=="GFLOPS" || $4=="GIOPS") { print $1"_"$4, $3 }'
}

parse_clpeak() {
    awk '
        !/:/ && /\(.*\)/ { sec=$0; gsub(/^[ \t]+|[ \t]+$/,"",sec); gsub(/[^A-Za-z0-9]+/,"_",sec); next }
        /:/ {
            split($0,a,":"); k=a[1]; gsub(/[ \t]/,"",k)
            if (sec!="" && k ~ /^(float|half|int|double|short|char|long|uint)/) print sec"_"k, a[2]+0
        }'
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

parse_samples() {
    awk -F, 'NR>1 && $2>0 { f+=$2; n++; if ($2>mx) mx=$2; if ($3>tm) tm=$3 }
             END { if (n>0) { print "gpu_freq_moy_MHz", f/n/1e6; print "gpu_freq_max_MHz", mx/1e6 }
                   if (tm>0) print "gpu_temp_max_C", tm/1000 }' "$1"
}

# -------------------------------------------------------------- commandes test
GL_BIN=""
for c in glmark2-es2-wayland glmark2-wayland glmark2-es2 glmark2; do
    command -v "$c" >/dev/null 2>&1 && { GL_BIN="$c"; break; }
done

have_tool() {
    case "$1" in
        vkpeak)  command -v vkpeak >/dev/null 2>&1 ;;
        clpeak)  command -v clpeak >/dev/null 2>&1 ;;
        vkmark)  command -v vkmark >/dev/null 2>&1 ;;
        glmark2) [ -n "$GL_BIN" ] ;;
        *) return 1 ;;
    esac
}

run_tool() {   # $1 = outil ; écrit sur stdout
    case "$1" in
        vkpeak)  vkpeak "${VKPEAK_DEV:-0}" ;;
        clpeak)  RUSTICL_ENABLE="${RUSTICL_ENABLE:-freedreno}" \
                 clpeak --compute-sp --compute-hp --compute-integer --global-bandwidth ;;
        vkmark)  vkmark -s "$SIZE" -p immediate ;;
        glmark2) "$GL_BIN" --off-screen -s "$SIZE" ;;
    esac
}

parser_for() {
    case "$1" in
        vkpeak) echo parse_vkpeak ;;
        clpeak) echo parse_clpeak ;;
        vkmark|glmark2) echo parse_fps ;;
    esac
}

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

for cfg in "${CONFIGS[@]}"; do
    cname="${cfg%%|*}"; cenv="${cfg#*|}"
    for t in "${TLIST[@]}"; do
        if ! have_tool "$t"; then
            echo "[$cname] $t : outil absent, ignoré"
            continue
        fi
        parser="$(parser_for "$t")"
        for ((i=1; i<=RUNS; i++)); do
            raw="$OUT/raw/${cname}_${t}_run${i}.txt"
            samples="$OUT/raw/${cname}_${t}_run${i}_samples.csv"
            echo "[$cname] $t, passe $i/$RUNS ..."
            start_sampler "$samples"
            # shellcheck disable=SC2086
            env $cenv timeout "$TIMEOUT" bash -c "$(declare -f run_tool); GL_BIN='$GL_BIN'; SIZE='$SIZE'; run_tool $t" \
                > "$raw" 2>&1
            rc=$?
            stop_sampler
            [ $rc -ne 0 ] && echo "   code retour $rc (voir $raw)"
            { "$parser" < "$raw"; parse_samples "$samples"; } | while read -r metric value; do
                [ -n "$metric" ] && [ -n "$value" ] && echo "$cname,$t,$metric,$i,$value" >> "$RESULTS"
            done
            [ "$i" -lt "$RUNS" ] && sleep "$COOLDOWN"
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

echo
echo "=== Synthèse (médiane) ==="
if command -v column >/dev/null 2>&1; then
    column -s, -t "$SUMMARY"
else
    cat "$SUMMARY"
fi
echo
echo "Résultats : $SUMMARY"
echo "Comparer avec une autre série : $0 compare AVANT/summary.csv $SUMMARY"
