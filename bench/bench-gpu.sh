#!/usr/bin/env bash
# bench-gpu.sh — benchmarks GPU reproductibles pour Adreno (freedreno / Turnip)
#
# Tests (les outils absents sont ignorés) :
#   vkpeak      calcul Vulkan (GFLOPS / GIOPS)
#   clpeak      calcul + bande passante mémoire + transfert CPU<->GPU + latence (OpenCL / rusticl)
#   vkmark      scènes Vulkan
#   glmark2     scènes OpenGL
#   benchncnn   réseaux de neurones en Vulkan (ms par modèle)
#   memtest     bande passante mémoire Vulkan (memtest_vulkan)
#   llama       llama.cpp backend Vulkan (tokens/s) — demande -m modele.gguf
#   sustained   vkpeak en boucle : chute de performance et de fréquence (bridage thermique)
#   app         une application mesurée avec MangoHud — demande -x "commande"
#
# Pendant chaque passe : fréquence GPU, température, puissance (batterie, débranche le
# chargeur), puis efficacité (score ou GFLOPS par watt). Médiane sur N passes.

set -u

RUNS=3
COOLDOWN=20
LABEL="$(date +%Y%m%d-%H%M%S)"
OUTROOT="$HOME/gpu-bench"
SIZE="1920x1080"
TESTS="vkpeak,clpeak,vkmark,glmark2,benchncnn,memtest,llama,sustained,app"
VARIANTS=0
TIMEOUT=300
SUSTAIN_SEC=300
APP_SEC=60
MEMTEST_SEC=30
APP_CMD=""
LLAMA_MODEL=""
BENCHNCNN_DIR="${BENCHNCNN_DIR:-$HOME/ncnn/benchmark}"

usage() {
cat <<'E'
Usage :
  bench-gpu.sh [options]              lancer les tests
  bench-gpu.sh compare A.csv B.csv    comparer deux summary.csv (A = avant, B = après)

Options :
  -n N        passes par test (défaut 3)
  -c SEC      pause de refroidissement entre deux passes (défaut 20)
  -l LABEL    nom de la série, ex. "mesa-base" (défaut : date)
  -o DIR      dossier racine des résultats (défaut ~/gpu-bench)
  -s WxH      taille de rendu vkmark/glmark2 (défaut 1920x1080)
  -t LISTE    tests, séparés par des virgules
              (défaut : vkpeak,clpeak,vkmark,glmark2,benchncnn,memtest,llama,sustained,app)
  -v          ajoute les variantes GMEM et sysmem (tests graphiques seulement)
  -m FICHIER  modèle .gguf pour le test llama
  -x "CMD"    application à mesurer avec MangoHud (test "app"), ex. -x "cemu -g jeu.rpx"
  -d SEC      durée de mesure de l'application (défaut 60)
  -S SEC      durée du test soutenu (défaut 300)
  -h          aide

Variables : BENCHNCNN_DIR (dossier benchmark de ncnn, défaut ~/ncnn/benchmark),
            VKPEAK_DEV (indice du GPU, défaut 0), RUSTICL_ENABLE (défaut freedreno).
E
}

# ---------------------------------------------------------------- comparaison
compare() {
    local a="$1" b="$2"
    [ -r "$a" ] && [ -r "$b" ] || { echo "Fichiers illisibles : $a / $b" >&2; exit 1; }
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

if [ "${1:-}" = "compare" ]; then
    [ $# -eq 3 ] || { echo "Usage : $0 compare A.csv B.csv" >&2; exit 1; }
    compare "$2" "$3"
fi

while getopts "n:c:l:o:s:t:vm:x:d:S:h" opt; do
    case "$opt" in
        n) RUNS="$OPTARG" ;;
        c) COOLDOWN="$OPTARG" ;;
        l) LABEL="$OPTARG" ;;
        o) OUTROOT="$OPTARG" ;;
        s) SIZE="$OPTARG" ;;
        t) TESTS="$OPTARG" ;;
        v) VARIANTS=1 ;;
        m) LLAMA_MODEL="$OPTARG" ;;
        x) APP_CMD="$OPTARG" ;;
        d) APP_SEC="$OPTARG" ;;
        S) SUSTAIN_SEC="$OPTARG" ;;
        h) usage; exit 0 ;;
        *) usage; exit 1 ;;
    esac
done

OUT="$OUTROOT/$LABEL"
mkdir -p "$OUT/raw" || { echo "Impossible de créer $OUT" >&2; exit 1; }
RESULTS="$OUT/results.csv"
echo "config,tool,metric,run,value" > "$RESULTS"

# Variables lues par run_tool (lancé dans un bash -c)
export SIZE APP_CMD APP_SEC LLAMA_MODEL BENCHNCNN_DIR SUSTAIN_SEC MEMTEST_SEC VKPEAK_DEV="${VKPEAK_DEV:-0}"
export RUSTICL_ENABLE="${RUSTICL_ENABLE:-freedreno}"

# ------------------------------------------------------------------ capteurs
DEVFREQ="$(ls -d /sys/class/devfreq/*gpu* 2>/dev/null | head -n1)"
GPUTEMP=""
for z in /sys/class/thermal/thermal_zone*; do
    [ -r "$z/type" ] || continue
    if grep -qi 'gpu' "$z/type"; then GPUTEMP="$z/temp"; break; fi
done
BATDIR=""
for d in /sys/class/power_supply/*; do
    [ "$(cat "$d/type" 2>/dev/null)" = "Battery" ] && { BATDIR="$d"; break; }
done

read_freq() { [ -n "$DEVFREQ" ] && cat "$DEVFREQ/cur_freq" 2>/dev/null || echo 0; }
read_temp() { [ -n "$GPUTEMP" ] && cat "$GPUTEMP" 2>/dev/null || echo 0; }
read_power() {   # microwatts (valeur absolue)
    [ -n "$BATDIR" ] || { echo 0; return; }
    local p c v
    if [ -r "$BATDIR/power_now" ]; then
        p="$(cat "$BATDIR/power_now" 2>/dev/null || echo 0)"; echo "${p#-}"; return
    fi
    c="$(cat "$BATDIR/current_now" 2>/dev/null || echo 0)"; c="${c#-}"
    v="$(cat "$BATDIR/voltage_now" 2>/dev/null || echo 0)"
    echo $(( c * v / 1000000 ))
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
    echo "--- batterie: ${BATDIR:-introuvable} état: $(cat "$BATDIR/status" 2>/dev/null || echo inconnu)"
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
        /[Ll]atency/ && /:/ { split($0,a,":"); print "latence_lancement_kernel_us", a[2]+0; next }
        !/:/ && /\(.*\)/ { sec=$0; gsub(/^[ \t]+|[ \t]+$/,"",sec); gsub(/[^A-Za-z0-9]+/,"_",sec); next }
        /:/ {
            split($0,a,":"); k=a[1]; gsub(/[ \t]/,"",k)
            if (sec!="" && k ~ /^(float|half|int|double|short|char|long|uint|enqueue|memcpy)/) print sec"_"k, a[2]+0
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

parse_benchncnn() {
    awk '{ for (i=1;i<=NF;i++) if ($i=="avg" && $(i+1)=="=") { print $1"_avg_ms", $(i+2); break } }'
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
        clpeak) echo parse_clpeak ;;
        vkmark|glmark2) echo parse_fps ;;
        benchncnn) echo parse_benchncnn ;;
        memtest) echo parse_memtest ;;
        llama) echo parse_llama ;;
    esac
}

get_metrics() {   # outil, sortie brute, échantillons, dossier MangoHud
    case "$1" in
        app) parse_mangohud "$4" ;;
        sustained) parse_sustained < "$2"; parse_trend "$3" ;;
        *) "$(parser_for "$1")" < "$2" ;;
    esac
}

# -------------------------------------------------------------- commandes test
GL_BIN=""
for c in glmark2-es2-wayland glmark2-wayland glmark2-es2 glmark2; do
    command -v "$c" >/dev/null 2>&1 && { GL_BIN="$c"; break; }
done
export GL_BIN

have_tool() {   # écrit la raison sur stdout si absent
    case "$1" in
        vkpeak|sustained)
            command -v vkpeak >/dev/null 2>&1 || { echo "vkpeak absent"; return 1; } ;;
        clpeak)  command -v clpeak >/dev/null 2>&1 || { echo "clpeak absent"; return 1; } ;;
        vkmark)  command -v vkmark >/dev/null 2>&1 || { echo "vkmark absent"; return 1; } ;;
        glmark2) [ -n "$GL_BIN" ] || { echo "glmark2 absent"; return 1; } ;;
        benchncnn)
            command -v benchncnn >/dev/null 2>&1 || { echo "benchncnn absent"; return 1; }
            [ -d "$BENCHNCNN_DIR" ] || { echo "dossier $BENCHNCNN_DIR introuvable (variable BENCHNCNN_DIR)"; return 1; } ;;
        memtest) command -v memtest_vulkan >/dev/null 2>&1 || { echo "memtest_vulkan absent"; return 1; } ;;
        llama)
            command -v llama-bench >/dev/null 2>&1 || { echo "llama-bench absent"; return 1; }
            [ -f "$LLAMA_MODEL" ] || { echo "pas de modèle (option -m)"; return 1; } ;;
        app)
            command -v mangohud >/dev/null 2>&1 || { echo "mangohud absent"; return 1; }
            [ -n "$APP_CMD" ] || { echo "pas de commande (option -x)"; return 1; } ;;
        *) echo "test inconnu"; return 1 ;;
    esac
    return 0
}

run_tool() {   # écrit sur stdout ; variables lues dans l'environnement
    case "$1" in
        vkpeak)  vkpeak "$VKPEAK_DEV" ;;
        clpeak)  clpeak --compute-sp --compute-hp --compute-integer --global-bandwidth \
                        --transfer-bandwidth --kernel-latency ;;
        vkmark)  vkmark -s "$SIZE" -p immediate ;;
        glmark2) "$GL_BIN" --off-screen -s "$SIZE" ;;
        benchncnn) cd "$BENCHNCNN_DIR" && benchncnn 8 4 0 "$VKPEAK_DEV" 0 ;;
        memtest) timeout "$MEMTEST_SEC" memtest_vulkan ;;
        llama)   llama-bench -m "$LLAMA_MODEL" -ngl 99 -p 512 -n 128 -r 2 ;;
        sustained)
            local end=$((SECONDS + SUSTAIN_SEC))
            while [ "$SECONDS" -lt "$end" ]; do vkpeak "$VKPEAK_DEV" | grep 'fp32-scalar'; done ;;
        app)     MANGOHUD_CONFIG="output_folder=$MH_DIR,autostart_log=2,log_duration=$APP_SEC,log_interval=0" \
                 mangohud bash -c "$APP_CMD" ;;
    esac
}

is_graphics() { case "$1" in vkmark|glmark2|app) return 0 ;; *) return 1 ;; esac; }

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
            if [ -n "$power" ]; then
                eff="$(printf '%s\n' "$metrics" | awk -v p="$power" \
                    'p>0 && ($1=="score" || $1=="fps_moy" || $1 ~ /(GFLOPS|GIOPS)/) { print $1"_par_W", $2/p }')"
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
