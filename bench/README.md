# bench

`bench-gpu.sh` : benchmarks GPU reproductibles pour Adreno (freedreno / Turnip).
Les outils absents sont ignorés (la raison est affichée).

| Test | Outil | Mesure |
|---|---|---|
| vkpeak | vkpeak | calcul Vulkan (GFLOPS, GIOPS) |
| clpeak | clpeak (rusticl) | calcul, bande passante mémoire, transfert CPU↔GPU, latence kernel |
| vkmark / glmark2 | vkmark, glmark2 | scènes Vulkan / OpenGL |
| gfxmicro | `vkbench/` (inclus) | fillrate, débit de textures, triangles/s, draw calls/s |
| benchncnn | benchncnn | réseaux de neurones en Vulkan (ms par modèle) |
| memtest | memtest_vulkan | hors défaut : incompatible avec Turnip (zone de 1,75 Go demandée, limite de 128 Mo) ; utiliser clpeak |
| llama | llama-bench (backend Vulkan) | tokens/s, avec `-m modele.gguf` |
| sustained | vkpeak en boucle | chute de perf, fréquence et température dans la durée |
| xfermicro | vkbench `-T xfer` | vitesse du CPU qui écrit/lit en mémoire visible par le GPU (par type de mémoire), soumissions/s avec et sans attente de fence, petites mises à jour (256 o à 1 Mo) comme DXVK |
| app | MangoHud | fps moyens, 1 % et 0,1 % bas d'une application, avec `-x "commande"` (optionnel : ajouté automatiquement avec `-x`, ignoré si MangoHud est absent) |

À chaque passe : fréquence GPU, température et puissance (batterie, **débrancher le chargeur**),
puis efficacité (score, fps, GFLOPS ou débit par watt). Médiane sur N passes.

La puissance est celle de toute la batterie (courant × tension, `power_now` est ignoré car fixe
sur certains appareils). Une mesure au repos de 3 s est faite avant les tests
(`puissance_repos_W` dans `meta.txt`) ; quand la charge dépasse le repos de plus de 0,3 W, les
valeurs `_par_W` sont calculées sur la puissance nette (`puissance_nette_W`). Garder l'écran dans le
même état d'une série à l'autre, chargeur débranché.

## vkbench (gfxmicro)

Outil en C, Vulkan 1.3 hors écran (pas de fenêtre), durées mesurées avec les timestamps GPU.

| Mesure | Ce que c'est |
|---|---|
| `fill_opaque_Gpix_s` | fillrate, quads plein écran opaques (64 par passe) |
| `fill_blend_Gpix_s` | fillrate avec blending additif (lecture + écriture) |
| `texture_bilinear_Gtex_s` | échantillons bilinéaires par seconde (8 par pixel, texture 1024² aléatoire) |
| `triangles_Mtri_s` | triangles par seconde (grille de triangles d'environ 1 pixel, 2 M par dessin) |
| `drawcalls_gpu_Mdraw_s` / `drawcalls_cpu_Mdraw_s` | draw calls par seconde : exécution GPU / enregistrement CPU |
| `drawcalls_pushconst_*` | idem avec une constante poussée avant chaque dessin |

Compilation (faite automatiquement par le script si possible) :
`make -C bench/vkbench` — dépendances : `gcc make vulkan-headers vulkan-icd-loader`.
Les shaders sont déjà compilés (`shaders_spv.h`) ; `make shaders` les recompile (glslang).
Utilisation seul : `vkbench -l` (liste des GPU), `vkbench -d 0 -s 1920x1080 -t 1 -T fill,tri`.

## Utilisation

```
./bench-gpu.sh -l base -v
./bench-gpu.sh -l mesa-new -v -m ~/modele.gguf -x "cemu -g jeu.rpx"
./bench-gpu.sh compare base mesa-new
./bench-gpu.sh history 'Gpix|score'
```

Options : `-n` passes, `-c` pause (s), `-l` nom de la série, `-o` dossier, `-s` taille,
`-t` tests, `-v` variantes GMEM/sysmem (tests graphiques), `-m` modèle gguf,
`-q` test rapide (1 passe, sans pause, tests raccourcis ; série « rapide-… », llama non comparable aux séries complètes), `-x` application, `-d` durée application, `-S` durée test soutenu, `-h` aide.

Variables : `GPU_BENCH_DIR` (résultats, défaut `~/gpu-bench`), `BENCHNCNN_DIR`
(dossier `benchmark` de ncnn, défaut `~/ncnn/benchmark`), `VKPEAK_DEV`, `RUSTICL_ENABLE`.

## Ce qui est enregistré pour comparer plus tard

Dans `~/gpu-bench/<série>/` :

- `meta.txt` : date, commande, version du script, modèle de l'appareil, OS, noyau (version, build,
  ligne de commande), GPU, pilote Vulkan et version de Mesa, paquets (pacman), devfreq du GPU
  (governor, fréquences min/max/disponibles), gouverneurs CPU, profil d'énergie, batterie,
  température début/fin, charge, variables d'environnement Mesa/Turnip/Zink/MangoHud/Wine, durée.
- `results.csv` : chaque passe de chaque mesure.
- `summary.csv` : médiane, min, max par mesure.
- `raw/` : sorties brutes, échantillons fréquence/température/puissance de chaque passe.

Et dans `~/gpu-bench/history.csv` : toutes les séries à la suite (date, série, noyau, pilote,
GPU, governor, fréquence max, profil, config, outil, mesure, médiane, min, max, passes, dossier).

`compare A B` affiche d'abord ce qui a changé dans le contexte (noyau, pilote, paquets,
variables...), puis le delta de chaque mesure. `history REGEX` suit une mesure dans le temps.

## vkmark et glmark2 sans affichage (TTY)

Sur un TTY (ni `WAYLAND_DISPLAY` ni `DISPLAY`), le script essaie automatiquement
plusieurs réglages jusqu'à obtenir un score : vkmark avec `--winsys headless`, puis
`display` (limité à la fréquence de l'écran) ; glmark2 en Wayland, X11, puis DRM
direct (`glmark2-es2-drm`, qui exige qu'aucun compositeur ne tienne le DRM).
Les tentatives sont visibles dans `raw/*_vkmark_run1.txt` (lignes `###`).
