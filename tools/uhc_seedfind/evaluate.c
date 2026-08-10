/* evaluate.c — rich evaluation of candidate seeds for ranking.
 * Reads seeds from argv (or stdin, one per line), prints a JSON-ish report
 * per seed: biome composition, village positions, nether structures, spawn,
 * and a quality score. */
#include "generator.h"
#include "finders.h"
#include "biomes.h"
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *bname(int id) {
    switch (id) {
    case ocean: return "ocean"; case plains: return "plains";
    case desert: return "desert"; case mountains: return "mountains";
    case forest: return "forest"; case taiga: return "taiga";
    case swamp: return "swamp"; case river: return "river";
    case frozen_ocean: return "frozen_ocean"; case frozen_river: return "frozen_river";
    case snowy_tundra: return "snowy_tundra"; case snowy_mountains: return "snowy_mountains";
    case mushroom_fields: return "mushroom_fields"; case beach: return "beach";
    case desert_hills: return "desert_hills"; case wooded_hills: return "wooded_hills";
    case taiga_hills: return "taiga_hills"; case jungle: return "jungle";
    case jungle_hills: return "jungle_hills"; case jungle_edge: return "jungle_edge";
    case deep_ocean: return "deep_ocean"; case stone_shore: return "stone_shore";
    case snowy_beach: return "snowy_beach"; case birch_forest: return "birch_forest";
    case dark_forest: return "dark_forest"; case snowy_taiga: return "snowy_taiga";
    case giant_tree_taiga: return "giant_tree_taiga"; case savanna: return "savanna";
    case savanna_plateau: return "savanna_plateau"; case badlands: return "badlands";
    case wooded_badlands_plateau: return "wooded_badlands_plateau";
    case badlands_plateau: return "badlands_plateau";
    case sunflower_plains: return "sunflower_plains"; case desert_lakes: return "desert_lakes";
    case flower_forest: return "flower_forest"; case ice_spikes: return "ice_spikes";
    case meadow: return "meadow"; case grove: return "grove";
    case snowy_slopes: return "snowy_slopes"; case jagged_peaks: return "jagged_peaks";
    case frozen_peaks: return "frozen_peaks"; case stony_peaks: return "stony_peaks";
    case mangrove_swamp: return "mangrove_swamp"; case cherry_grove: return "cherry_grove";
    case pale_garden: return "pale_garden";
    case deep_dark: return "deep_dark"; case dripstone_caves: return "dripstone_caves";
    case lush_caves: return "lush_caves";
    case old_growth_birch_forest: return "old_growth_birch_forest";
    case old_growth_spruce_taiga: return "old_growth_spruce_taiga";
    case windswept_forest: return "windswept_forest";
    case windswept_gravelly_hills: return "windswept_gravelly_hills";
    case windswept_savanna: return "windswept_savanna";
    case eroded_badlands: return "eroded_badlands";
    default: return "other";
    }
}

int main(int argc, char **argv) {
    int mc = MC_NEWEST;   /* was MC_1_21; tracks the lib's newest version (26.2 after port) */
    int R = 2000;
    Generator g, gn;
    setupGenerator(&g, mc, 0);
    setupGenerator(&gn, mc, 0);

    /* collect seeds */
    uint64_t seeds[256]; int ns = 0;
    for (int i = 1; i < argc && ns < 256; i++) {
        if (argv[i][0] >= '0' && argv[i][0] <= '9')
            seeds[ns++] = strtoull(argv[i], NULL, 0);
    }
    if (ns == 0) {
        char line[64];
        while (ns < 256 && fgets(line, sizeof(line), stdin)) {
            uint64_t s = strtoull(line, NULL, 0);
            if (s || line[0]=='0') seeds[ns++] = s;
        }
    }

    StructureConfig vc, fc, bc, ac, tc;
    getStructureConfig(Village, mc, &vc);
    getStructureConfig(Fortress, mc, &fc);
    getStructureConfig(Bastion, mc, &bc);
    getStructureConfig(Ancient_City, mc, &ac);
    getStructureConfig(Trial_Chambers, mc, &tc);

    printf("[\n");
    for (int si = 0; si < ns; si++) {
        uint64_t seed = seeds[si];
        applySeed(&g, DIM_OVERWORLD, seed);
        applySeed(&gn, DIM_NETHER, seed);
        int step = 64, n = (2*R)/step, x0 = -R, y = 100;  /* y=100: surface, not cave biomes */
        int hist[256] = {0}, total = 0;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < n; j++) {
                int bx = x0+i*step, bz = x0+j*step;
                int b = getBiomeAt(&g, 1, bx, y, bz);
                hist[b&255]++; total++;
            }

        /* villages */
        Pos vp[64]; int nv = 0;
        int vrmin = (int)floor(-(double)R/(vc.regionSize<<4));
        int vrmax = (int)floor((double)(R-1)/(vc.regionSize<<4));
        for (int rx = vrmin; rx <= vrmax && nv < 64; rx++)
            for (int rz = vrmin; rz <= vrmax && nv < 64; rz++) {
                Pos p;
                if (!getStructurePos(Village, mc, seed, rx, rz, &p)) continue;
                if (p.x < -R || p.x >= R || p.z < -R || p.z >= R) continue;
                if (isViableStructurePos(Village, &g, p.x, p.z, 0)) vp[nv++] = p;
            }

        /* nether — count on 2000x2000 (half radius), not 4000x4000 */
        Pos fp[64], bp[64]; int nf = 0, nb = 0;
        int NR = R / 2;  /* 1000 -> 2000x2000 nether area */
        int nrmin = (int)floor(-(double)NR/(fc.regionSize<<4));
        int nrmax = (int)floor((double)(NR-1)/(fc.regionSize<<4));
        for (int rx = nrmin; rx <= nrmax; rx++)
            for (int rz = nrmin; rz <= nrmax; rz++) {
                Pos pf, pb;
                if (!getStructurePos(Fortress, mc, seed, rx, rz, &pf)) continue;
                if (pf.x < -NR || pf.x >= NR || pf.z < -NR || pf.z >= NR) continue;
                if (isViableStructurePos(Fortress, &gn, pf.x, pf.z, 0) && nf < 64) fp[nf++] = pf;
                if (!getStructurePos(Bastion, mc, seed, rx, rz, &pb)) continue;
                if (pb.x < -NR || pb.x >= NR || pb.z < -NR || pb.z >= NR) continue;
                if (isViableStructurePos(Bastion, &gn, pb.x, pb.z, 0) && nb < 64) bp[nb++] = pb;
            }

        /* biome at 0,0 (meetup zone) — y=100 to avoid cave biomes */
        int biome00 = getBiomeAt(&g, 1, 0, 100, 0);

        /* ancient cities + trial chambers (display only, 4000x4000) */
        int nac = 0, ntc = 0;
        int acrmin = (int)floor(-(double)R/(ac.regionSize<<4));
        int acrmax = (int)floor((double)(R-1)/(ac.regionSize<<4));
        for (int rx = acrmin; rx <= acrmax; rx++)
            for (int rz = acrmin; rz <= acrmax; rz++) {
                Pos p;
                if (getStructurePos(Ancient_City, mc, seed, rx, rz, &p))
                    if (p.x >= -R && p.x < R && p.z >= -R && p.z < R)
                        if (isViableStructurePos(Ancient_City, &g, p.x, p.z, 0)) nac++;
            }
        int tcrmin = (int)floor(-(double)R/(tc.regionSize<<4));
        int tcrmax = (int)floor((double)(R-1)/(tc.regionSize<<4));
        for (int rx = tcrmin; rx <= tcrmax; rx++)
            for (int rz = tcrmin; rz <= tcrmax; rz++) {
                Pos p;
                if (getStructurePos(Trial_Chambers, mc, seed, rx, rz, &p))
                    if (p.x >= -R && p.x < R && p.z >= -R && p.z < R)
                        if (isViableStructurePos(Trial_Chambers, &g, p.x, p.z, 0)) ntc++;
            }

        /* quality score: villages + nether structures (no spawn bonus) */
        int score = nv * 10 + nf * 3 + nb * 3;

        printf("  {\n");
        printf("    \"seed\": %" PRId64 ",\n", (int64_t)seed);
        printf("    \"score\": %d,\n", score);
        printf("    \"ancient_cities\": %d,\n", nac);
        printf("    \"trial_chambers\": %d,\n", ntc);
        printf("    \"biome_00\": \"%s\",\n", bname(biome00));
        printf("    \"villages\": %d,\n", nv);
        printf("    \"fortresses\": %d,\n", nf);
        printf("    \"bastions\": %d,\n", nb);
        printf("    \"biome_top\": [");
        int printed = 0;
        for (int b = 0; b < 256 && printed < 8; b++) {
            if (hist[b] == 0) continue;
            if (printed) printf(", ");
            printf("{\"%s\": %.1f}", bname(b), 100.0*hist[b]/total);
            printed++;
        }
        printf("],\n");
        printf("    \"village_pos\": [");
        for (int i = 0; i < nv; i++) { if (i) printf(","); printf("[%d,%d]", vp[i].x, vp[i].z); }
        printf("],\n");
        printf("    \"fortress_pos\": [");
        for (int i = 0; i < nf; i++) { if (i) printf(","); printf("[%d,%d]", fp[i].x, fp[i].z); }
        printf("],\n");
        printf("    \"bastion_pos\": [");
        for (int i = 0; i < nb; i++) { if (i) printf(","); printf("[%d,%d]", bp[i].x, bp[i].z); }
        printf("]\n");
        printf("  }%s\n", si < ns-1 ? "," : "");
    }
    printf("]\n");
    return 0;
}
