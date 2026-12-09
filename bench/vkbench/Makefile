# vkbench : micro-benchmarks Vulkan (fillrate, textures, triangles/s, draw calls/s)
# Dépendances : gcc, make, vulkan-headers, vulkan-icd-loader (libvulkan)
# Les shaders sont déjà compilés dans shaders_spv.h. Pour les recompiler : make shaders (glslang).

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
SHADERS  = fill.vert fill.frag tex.frag tri.vert draw.vert

vkbench: vkbench.c shaders_spv.h
	$(CC) $(CFLAGS) -o $@ vkbench.c -lvulkan -lm

shaders:
	@for s in $(SHADERS); do \
	  n=$$(echo $$s | tr . _); \
	  glslangValidator -V --target-env vulkan1.3 --vn $$n -o shaders/$$n.h shaders/$$s || exit 1; \
	done
	@{ echo '#include <stdint.h>'; cat shaders/*.h | grep -v '#pragma once'; } > shaders_spv.h
	@rm -f shaders/*.h

clean:
	rm -f vkbench

.PHONY: shaders clean
