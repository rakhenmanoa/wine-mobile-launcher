# bench

`bench-gpu.sh` : benchmarks GPU reproductibles pour Adreno (freedreno / Turnip).

Lance vkpeak, clpeak, vkmark et glmark2, relève la fréquence et la température du GPU
pendant chaque passe, calcule la médiane sur N passes et compare deux séries.

```
./bench-gpu.sh -l base -v
./bench-gpu.sh -l mesa-new -v
./bench-gpu.sh compare ~/gpu-bench/base/summary.csv ~/gpu-bench/mesa-new/summary.csv
```

Options : `-n` passes, `-c` pause (s), `-l` nom de la série, `-o` dossier, `-s` taille,
`-t` tests, `-v` variantes GMEM/sysmem, `-h` aide.
