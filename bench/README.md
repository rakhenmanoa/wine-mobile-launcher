# bench

`bench-gpu.sh` : benchmarks GPU reproductibles pour Adreno (freedreno / Turnip).
Les outils absents sont ignorés.

| Test | Outil | Mesure |
|---|---|---|
| vkpeak | vkpeak | calcul Vulkan (GFLOPS, GIOPS) |
| clpeak | clpeak (rusticl) | calcul, bande passante mémoire, transfert CPU↔GPU, latence kernel |
| vkmark / glmark2 | vkmark, glmark2 | scènes Vulkan / OpenGL |
| benchncnn | benchncnn | réseaux de neurones en Vulkan (ms par modèle) |
| memtest | memtest_vulkan | bande passante mémoire Vulkan |
| llama | llama-bench (backend Vulkan) | tokens/s, avec `-m modele.gguf` |
| sustained | vkpeak en boucle | chute de perf, fréquence et température dans la durée |
| app | MangoHud | fps moyens, 1 % et 0,1 % bas d'une application, avec `-x "commande"` |

À chaque passe : fréquence GPU, température et puissance (batterie, **débrancher le chargeur**),
puis efficacité (score, fps ou GFLOPS par watt). Médiane sur N passes.

```
./bench-gpu.sh -l base -v
./bench-gpu.sh -l mesa-new -v -m ~/modele.gguf -x "cemu -g jeu.rpx"
./bench-gpu.sh compare ~/gpu-bench/base/summary.csv ~/gpu-bench/mesa-new/summary.csv
```

Options : `-n` passes, `-c` pause (s), `-l` nom de la série, `-o` dossier, `-s` taille,
`-t` tests, `-v` variantes GMEM/sysmem (tests graphiques), `-m` modèle gguf,
`-x` application, `-d` durée application, `-S` durée test soutenu, `-h` aide.

Variables : `BENCHNCNN_DIR` (dossier `benchmark` de ncnn, défaut `~/ncnn/benchmark`),
`VKPEAK_DEV`, `RUSTICL_ENABLE`.
