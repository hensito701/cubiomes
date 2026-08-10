/*
 * uhc_seedfind.c — config-driven UHC seed finder built on cubiomes.
 *
 * Policy (matches the Espectral UHC scatter model):
 *   - Map is 4000x4000 centered on 0,0 (block range -2000..+2000).
 *   - CORE  (|x|,|z| <= 200):  HARD BAN ocean, mangrove_swamp, snowy_slopes.
 *   - MID   (200 < r <= 1900): SOFT CAP — desert/ocean/snow/badlands kept
 *                              uncommon (count threshold). Savanna is FREE.
 *   - EDGE  (1900 < r <= 2000): HARD BAN ocean, mushroom_fields, snow-family,
 *                              desert, mangrove_swamp, badlands.
 *   - Villages: >= min_villages in the map (default 12).
 *   - Nether:   >= min_fortresses AND >= min_bastions in 4000x4000.
 *
 * Staging (cheapest first):
 *   1. Nether 48-bit structure positions + biome viability (fort/bast split).
 *   2. Overworld 48-bit village region positions + biome viability.
 *   3. Full biome gen: core hard-ban, edge hard-ban, mid soft-cap.
 *
 * Config is a tiny line-based key=value file (see uhc_seedfind.conf).
 * Output: one seed per line to stdout (and a richer log to stderr).
 */
#include "generator.h"
#include "finders.h"
#include "biomes.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <pthread.h>
#include <math.h>

/* ---------------------------------------------------------------- config */

typedef struct {
    int      mc;
    int      map_radius;      /* 2000 -> 4000x4000 */
    int      core_radius;     /* 200 */
    int      edge_inner;      /* 1900 */
    int      min_villages;    /* 12 */
    int      min_fortresses;  /* 5  */
    int      min_bastions;    /* 5  */
    int      mid_desert_pct;   /* max % of mid-band samples (savanna free, ice_spikes free) */
    int      mid_ocean_pct;
    int      mid_snow_pct;
    int      mid_badlands_pct;
    int      edge_ban_pct_max;  /* max % of edge-ring samples that may be banned */
    int      scatter_pct_max;   /* max % of dense perimeter samples that may be bad-scatter */
    int      scatter_max_run;   /* max consecutive bad-scatter samples (no long bad stretch) */
    uint64_t start_seed;
    uint64_t seed_limit;      /* 0 = unlimited */
    int      threads;
    int      target_hits;     /* stop after this many hits (0 = unlimited) */
    char     ban_biomes[256];     /* csv of biome names/ids, hard-banned anywhere (empty = off) */
    char     require_biomes[256]; /* csv of biome names/ids, must all appear (empty = off) */
} Config;

/* ---------------------------------------------------------------- version parse */

/* Normalize a version string ("1_21" -> "1.21", trims spaces and inline '#'
 * comments) and map it to a cubiomes MCVersion. The 26.x names are handled
 * explicitly so the tool still builds against a base lib that predates MC_26_2
 * (in that case they resolve to MC_NEWEST, which IS the 26.2 mapping once the
 * library has it). */
static int parse_mc(const char *s) {
    char buf[32];
    size_t n = 0;
    for (size_t i = 0; s[i] && n < sizeof(buf)-1; i++) {
        char ch = s[i];
        if (ch == '#') break;              /* strip inline comment */
        if (ch == '_') ch = '.';
        if (ch != ' ' && ch != '\t') buf[n++] = ch;
    }
    buf[n] = 0;
    if (!buf[0]) return MC_NEWEST;
#if MC_NEWEST > MC_1_21_WD
    if (!strcmp(buf,"26.2") || !strcmp(buf,"1.26.2")) return MC_26_2;
    if (!strcmp(buf,"26.1") || !strcmp(buf,"1.26.1")) return MC_26_1;
#else
    if (!strcmp(buf,"26.2") || !strcmp(buf,"1.26.2")
     || !strcmp(buf,"26.1") || !strcmp(buf,"1.26.1")) return MC_NEWEST;
#endif
    {
        int v = str2mc(buf);               /* "1.21", "1.21.3", "1.20", ... */
        if (v != MC_UNDEF) return v;
    }
    return atoi(s);                        /* bare numeric enum value fallback */
}

/* biome id sets --------------------------------------------------------- */

/* HARD-banned everywhere they appear in their zone. */
static const int CORE_BAN[] = {
    ocean, deep_ocean, warm_ocean, lukewarm_ocean, cold_ocean,
    deep_warm_ocean, deep_lukewarm_ocean, deep_cold_ocean, deep_frozen_ocean,
    frozen_ocean, mangrove_swamp, snowy_slopes
};
#define CORE_BAN_N (int)(sizeof(CORE_BAN)/sizeof(int))

static const int EDGE_BAN[] = {
    ocean, deep_ocean, warm_ocean, lukewarm_ocean, cold_ocean,
    deep_warm_ocean, deep_lukewarm_ocean, deep_cold_ocean, deep_frozen_ocean,
    frozen_ocean, mushroom_fields, mushroom_field_shore,
    snowy_tundra, ice_spikes, snowy_taiga, snowy_taiga_hills,
    snowy_beach, frozen_river, snowy_plains,
    desert, desert_hills,
    mangrove_swamp, badlands, wooded_badlands_plateau, badlands_plateau,
    eroded_badlands, modified_wooded_badlands_plateau, modified_badlands_plateau,
    wooded_badlands
};
#define EDGE_BAN_N (int)(sizeof(EDGE_BAN)/sizeof(int))

static int is_snow_for_cap(int id) {
    switch (id) {
    case snowy_tundra: case snowy_taiga: case snowy_taiga_hills:
    case snowy_beach: case frozen_river: case frozen_ocean:
    case deep_frozen_ocean: case snowy_slopes:
    case snowy_mountains: case snowy_taiga_mountains:
        return 1;
    }
    return 0;
}
static int is_ocean_for_cap(int id) { return isOceanic(id); }
static int is_badlands_for_cap(int id) { return isMesa(id); }
static int is_desert_for_cap(int id) { return id == desert || id == desert_hills; }

/* fast membership ------------------------------------------------------- */
static int in_list(int id, const int *list, int n) {
    for (int i = 0; i < n; i++) if (list[i] == id) return 1;
    return 0;
}

/* conf-driven extra biome policy (resolved once at startup):
 *   ban_biomes     — hard-ban anywhere in the sampled map (extends the built-in
 *                    CORE/EDGE hard bans without recompiling).
 *   require_biomes — every listed biome must appear at least once in the map.
 * Empty lists = policy disabled, which preserves the original behavior. */
#define POLICY_MAX 64
static int BAN_IDS[POLICY_MAX]; static int BAN_N = 0;
static int REQ_IDS[POLICY_MAX]; static int REQ_N = 0;
static int REQ_SEEN[POLICY_MAX];

/* Resolve a comma-separated list of biome names (or bare numeric ids) into
 * ids using the library's biome2str name map for the configured version.
 * Returns the number of ids written; unresolved names are warned and skipped. */
static int resolve_biome_list(const Config *c, const char *csv, int *out, int maxn) {
    int n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", csv);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok && n < maxn; tok = strtok_r(NULL, ",", &save)) {
        while (*tok==' '||*tok=='\t') tok++;
        char *e = tok + strlen(tok);
        while (e>tok && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r')) *--e = 0;
        if (!*tok) continue;
        int id = -1;
        if (tok[0] >= '0' && tok[0] <= '9') {
            id = atoi(tok);
        } else {
            for (int i = 0; i < 256; i++) {
                const char *nm = biome2str(c->mc, i);
                if (nm && !strcmp(nm, tok)) { id = i; break; }
            }
        }
        if (id < 0 || id > 255) {
            fprintf(stderr, "warning: biome '%s' not found for mc=%d, skipping\n",
                    tok, c->mc);
            continue;
        }
        if (!in_list(id, out, n)) out[n++] = id;
    }
    return n;
}

static void resolve_biome_policy(const Config *c) {
    BAN_N = resolve_biome_list(c, c->ban_biomes, BAN_IDS, POLICY_MAX);
    REQ_N = resolve_biome_list(c, c->require_biomes, REQ_IDS, POLICY_MAX);
    if (BAN_N || REQ_N) {
        fprintf(stderr, "policy: ban_biomes=[");
        for (int i = 0; i < BAN_N; i++) fprintf(stderr, "%s%d", i?",":"", BAN_IDS[i]);
        fprintf(stderr, "] require_biomes=[");
        for (int i = 0; i < REQ_N; i++) fprintf(stderr, "%s%d", i?",":"", REQ_IDS[i]);
        fprintf(stderr, "]\n");
    }
}

/* bad scatter biomes: no food / ugly / annoying for a UHC start.
 * Used for the dense perimeter scan (scatter points are random along edges). */
static int is_bad_scatter(int id) {
    switch (id) {
    case ocean: case deep_ocean: case warm_ocean: case lukewarm_ocean:
    case cold_ocean: case deep_warm_ocean: case deep_lukewarm_ocean:
    case deep_cold_ocean: case deep_frozen_ocean: case frozen_ocean:
    case mushroom_fields: case mushroom_field_shore:
    case snowy_tundra: case ice_spikes: case snowy_taiga: case snowy_taiga_hills:
    case snowy_beach: case frozen_river:
    case desert: case desert_hills:
    case mangrove_swamp: case badlands: case wooded_badlands_plateau:
    case badlands_plateau: case eroded_badlands:
    case modified_wooded_badlands_plateau: case modified_badlands_plateau:
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- config parse */

static void config_defaults(Config *c) {
    c->mc = parse_mc("26.2");  /* conf key overrides; MC_26_2 once the lib has it */
    c->map_radius = 2000;
    c->core_radius = 200;
    c->edge_inner = 1900;
    c->min_villages = 12;
    c->min_fortresses = 5;
    c->min_bastions = 5;
    c->mid_desert_pct = 8;     /* avg is ~1.2%; 8% is generous, still uncommon */
    c->mid_ocean_pct = 15;     /* avg ~12%; 15% allows normal coasts, blocks ocean-dominated */
    c->mid_snow_pct = 8;       /* avg ~5%; 8% keeps snow uncommon */
    c->mid_badlands_pct = 5;   /* avg ~0.7%; 5% is generous */
    c->scatter_pct_max = 10;   /* max 10% of perimeter in bad-scatter biomes */
    c->scatter_max_run = 3;    /* no more than 3 consecutive bad samples (96 blocks) */
    c->edge_ban_pct_max = 15;
    c->start_seed = 0;
    c->seed_limit = 0;
    c->threads = 4;
    c->target_hits = 0;
    c->ban_biomes[0] = 0;      /* policy off by default (original behavior) */
    c->require_biomes[0] = 0;
}

static int config_load(Config *c, const char *path) {
    config_defaults(c);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0') continue;
        char key[64]; char val[128];
        if (sscanf(p, "%63[^=]=%127[^\n]", key, val) != 2) continue;
        /* trim trailing spaces from key: %63[^=] keeps everything up to '=',
         * including the alignment spaces in "key = value" lines */
        char *ke = key + strlen(key);
        while (ke > key && (ke[-1]==' '||ke[-1]=='\t')) *--ke = 0;
        /* trim trailing spaces from val */
        char *e = val + strlen(val);
        while (e > val && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r')) *--e = 0;
        /* strip inline comments */
        char *hp = strchr(val, '#');
        if (hp) {
            *hp = 0;
            while (hp > val && (hp[-1]==' '||hp[-1]=='\t')) *--hp = 0;
        }
        if      (!strcmp(key,"mc"))              c->mc = parse_mc(val);
        else if (!strcmp(key,"map_radius"))      c->map_radius = atoi(val);
        else if (!strcmp(key,"core_radius"))     c->core_radius = atoi(val);
        else if (!strcmp(key,"edge_inner"))      c->edge_inner = atoi(val);
        else if (!strcmp(key,"min_villages"))    c->min_villages = atoi(val);
        else if (!strcmp(key,"min_fortresses"))  c->min_fortresses = atoi(val);
        else if (!strcmp(key,"min_bastions"))    c->min_bastions = atoi(val);
        else if (!strcmp(key,"mid_desert_pct"))  c->mid_desert_pct = atoi(val);
        else if (!strcmp(key,"mid_ocean_pct"))   c->mid_ocean_pct = atoi(val);
        else if (!strcmp(key,"mid_snow_pct"))    c->mid_snow_pct = atoi(val);
        else if (!strcmp(key,"mid_badlands_pct"))c->mid_badlands_pct = atoi(val);
        else if (!strcmp(key,"start_seed"))      c->start_seed = strtoull(val,NULL,0);
        else if (!strcmp(key,"seed_limit"))      c->seed_limit = strtoull(val,NULL,0);
        else if (!strcmp(key,"threads"))         c->threads = atoi(val);
        else if (!strcmp(key,"edge_ban_pct_max")) c->edge_ban_pct_max = atoi(val);
        else if (!strcmp(key,"scatter_pct_max")) c->scatter_pct_max = atoi(val);
        else if (!strcmp(key,"scatter_max_run")) c->scatter_max_run = atoi(val);
        else if (!strcmp(key,"target_hits"))     c->target_hits = atoi(val);
        else if (!strcmp(key,"ban_biomes"))      snprintf(c->ban_biomes, sizeof(c->ban_biomes), "%s", val);
        else if (!strcmp(key,"require_biomes"))  snprintf(c->require_biomes, sizeof(c->require_biomes), "%s", val);
    }
    resolve_biome_policy(c);   /* needs mc fully parsed first */
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------------- shared state */

static Config        CFG;
static volatile int  STOP = 0;          /* set when target_hits reached */
static pthread_mutex_t OUT_LOCK = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t HIT_LOCK = PTHREAD_MUTEX_INITIALIZER;
static int            HIT_COUNT = 0;
static uint64_t       SEEDS_SCANNED = 0; /* atomic-ish via lock */
static time_t         T0;

/* lower-48-bit dedup: two seeds sharing lower48 have identical nether.
 * Track emitted lower48 values in a simple hash set. */
#define L48_CAP 65536
static uint64_t       L48_SET[L48_CAP];  /* 0 = empty slot */
static int            L48_COUNT = 0;

/* returns 1 if inserted (new), 0 if already present */
static int l48_insert(uint64_t lower48) {
    if (lower48 == 0) lower48 = 1;  /* avoid sentinel collision */
    uint64_t mask = L48_CAP - 1;
    uint64_t i = (lower48 * 11400714819323198485ULL) & mask;
    for (int probes = 0; probes < 64; probes++) {
        if (L48_SET[i] == 0) { L48_SET[i] = lower48; L48_COUNT++; return 1; }
        if (L48_SET[i] == lower48) return 0;
        i = (i + 1) & mask;
    }
    return 0;  /* table full in this probe window */
}

/* ---------------------------------------------------------------- nether gate */

/* Count fortresses & bastions in the nether for a seed. Returns 1 if both
 * thresholds met. Uses 48-bit structure positions (cheap) then biome viability
 * (expensive) only for the regions that have an attempt in-bounds. */
static int nether_gate(Generator *gn, uint64_t seed, const Config *c,
                       int *fort_out, int *bast_out) {
    StructureConfig fc, bc;
    if (!getStructureConfig(Fortress, c->mc, &fc)) return 0;
    if (!getStructureConfig(Bastion,  c->mc, &bc)) return 0;

    int R = c->map_radius;
    int rmin = (int)floor(-(double)R / (fc.regionSize << 4));
    int rmax = (int)floor((double)(R - 1) / (fc.regionSize << 4));

    int fort = 0, bast = 0;
    for (int rx = rmin; rx <= rmax; rx++) {
        for (int rz = rmin; rz <= rmax; rz++) {
            Pos pf, pb;
            /* fortress and bastion share salt/region; in 1.18+ getStructurePos
             * handles the mutual-exclusion logic. */
            if (!getStructurePos(Fortress, c->mc, seed, rx, rz, &pf)) continue;
            if (pf.x < -R || pf.x >= R || pf.z < -R || pf.z >= R) continue;
            if (isViableStructurePos(Fortress, gn, pf.x, pf.z, 0)) {
                fort++;
                continue; /* a fortress here means no bastion in this region */
            }
            if (!getStructurePos(Bastion, c->mc, seed, rx, rz, &pb)) continue;
            if (pb.x < -R || pb.x >= R || pb.z < -R || pb.z >= R) continue;
            if (isViableStructurePos(Bastion, gn, pb.x, pb.z, 0)) {
                bast++;
            }
        }
    }
    *fort_out = fort;
    *bast_out = bast;
    return fort >= c->min_fortresses && bast >= c->min_bastions;
}

/* ---------------------------------------------------------------- village gate */

static int village_gate(Generator *g, uint64_t seed, const Config *c,
                        int *vil_out) {
    StructureConfig vc;
    if (!getStructureConfig(Village, c->mc, &vc)) return 0;

    int R = c->map_radius;
    int rmin = (int)floor(-(double)R / (vc.regionSize << 4));
    int rmax = (int)floor((double)(R - 1) / (vc.regionSize << 4));

    int vil = 0;
    for (int rx = rmin; rx <= rmax; rx++) {
        for (int rz = rmin; rz <= rmax; rz++) {
            Pos p;
            if (!getStructurePos(Village, c->mc, seed, rx, rz, &p)) continue;
            if (p.x < -R || p.x >= R || p.z < -R || p.z >= R) continue;
            if (isViableStructurePos(Village, g, p.x, p.z, 0)) vil++;
        }
    }
    *vil_out = vil;
    return vil >= c->min_villages;
}

/* ---------------------------------------------------------------- biome gate */

/* Sample the map on a 1:64 grid (block coords divisible by 64) and enforce:
 *  - core hard-ban
 *  - edge hard-ban
 *  - mid soft-cap counts
 * Returns 1 if all pass. */
static int biome_gate(Generator *g, const Config *c) {
    int R = c->map_radius;
    int step = 64;                       /* 1:64 sampling */
    int n = (2 * R) / step;              /* samples per axis */
    int x0 = -R;
    int desert = 0, ocean = 0, snow = 0, badlands = 0;
    int edge_samples = 0, edge_banned = 0, mid_samples = 0;
    int y = 64;                          /* near sea level, block scale */
    memset(REQ_SEEN, 0, sizeof(REQ_SEEN));

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            int bx = x0 + i * step;
            int bz = x0 + j * step;
            int ax = bx < 0 ? -bx : bx;
            int az = bz < 0 ? -bz : bz;
            int r = ax > az ? ax : az;   /* Chebyshev distance from 0,0 */

            int b = getBiomeAt(g, 1, bx, y, bz);

            /* conf-driven policy: hard-ban anywhere in the map sample */
            if (BAN_N && in_list(b, BAN_IDS, BAN_N)) return 0;
            for (int k = 0; k < REQ_N; k++) if (b == REQ_IDS[k]) REQ_SEEN[k] = 1;

            if (r <= c->core_radius) {
                if (in_list(b, CORE_BAN, CORE_BAN_N)) return 0;
            } else if (r > c->edge_inner) {
                edge_samples++;
                if (in_list(b, EDGE_BAN, EDGE_BAN_N)) edge_banned++;
            } else {
                mid_samples++;
                if (is_desert_for_cap(b))  desert++;
                if (is_ocean_for_cap(b))   ocean++;
                if (is_snow_for_cap(b))    snow++;
                if (is_badlands_for_cap(b))badlands++;
            }
        }
    }
    if (mid_samples > 0) {
        if (100 * desert   / mid_samples > c->mid_desert_pct)   return 0;
        if (100 * ocean    / mid_samples > c->mid_ocean_pct)    return 0;
        if (100 * snow     / mid_samples > c->mid_snow_pct)     return 0;
        if (100 * badlands / mid_samples > c->mid_badlands_pct) return 0;
    }
    if (edge_samples > 0) {
        int pct = (int)(100.0 * edge_banned / edge_samples);
        if (pct > c->edge_ban_pct_max) return 0;
    }
    /* every required biome must have been seen somewhere in the map */
    for (int k = 0; k < REQ_N; k++) if (!REQ_SEEN[k]) return 0;
    return 1;
}

/* Dense perimeter scan: scatter points are RANDOM along the 4 edges at
 * ±(map_radius - 2). Sample every 32 blocks (matching real scatter granularity)
 * and reject if too many bad-scatter biomes, or any long consecutive bad run. */
static int scatter_gate(Generator *g, const Config *c) {
    int edge = c->map_radius - 2;   /* BORDER_OFFSET=2, matches ScatterService */
    int step = 32;
    int y = 64;
    int total = 0, bad = 0, cur_run = 0, worst_run = 0;

    for (int t = -edge; t <= edge; t += step) {
        /* 4 edges: N(z=-edge), S(z=+edge), W(x=-edge), E(x=+edge) */
        int xs[4] = {t, t, -edge, edge};
        int zs[4] = {-edge, edge, t, t};
        for (int e = 0; e < 4; e++) {
            int b = getBiomeAt(g, 1, xs[e], y, zs[e]);
            if (BAN_N && in_list(b, BAN_IDS, BAN_N)) return 0;  /* conf hard-ban */
            total++;
            if (is_bad_scatter(b)) {
                bad++;
                cur_run++;
                if (cur_run > worst_run) worst_run = cur_run;
            } else {
                cur_run = 0;
            }
        }
    }
    if (total > 0) {
        double pct = 100.0 * bad / total;
        if (pct > c->scatter_pct_max) return 0;
    }
    if (worst_run > c->scatter_max_run) return 0;
    return 1;
}

/* ---------------------------------------------------------------- worker */

typedef struct {
    int tid;
} TArg;

static void *worker(void *arg) {
    TArg *ta = (TArg *)arg;
    Generator g, gn;
    setupGenerator(&g,  CFG.mc, 0);
    setupGenerator(&gn, CFG.mc, 0);

    uint64_t seed = CFG.start_seed + (uint64_t)ta->tid;
    uint64_t stride = (uint64_t)CFG.threads;
    uint64_t local_scanned = 0;

    while (!STOP) {
        if (CFG.seed_limit && local_scanned >= CFG.seed_limit) break;

        /* stage 1: nether (needs seed applied to nether dim) */
        applySeed(&gn, DIM_NETHER, seed);
        int fort, bast;
        if (!nether_gate(&gn, seed, &CFG, &fort, &bast)) goto next;

        /* stage 2: villages (overworld) */
        applySeed(&g, DIM_OVERWORLD, seed);
        int vil;
        if (!village_gate(&g, seed, &CFG, &vil)) goto next;

        /* stage 3: biome policy */
        if (!biome_gate(&g, &CFG)) goto next;

        /* stage 4: dense scatter-perimeter check (random scatter along edges) */
        if (!scatter_gate(&g, &CFG)) goto next;

        /* HIT — check lower-48 dedup under lock */
        {
            pthread_mutex_lock(&HIT_LOCK);
            uint64_t lower48 = seed & 0xFFFFFFFFFFFFULL;
            if (!l48_insert(lower48)) {
                /* duplicate lower-48 family: same nether, skip */
                pthread_mutex_unlock(&HIT_LOCK);
                fprintf(stderr, "[SKIP] seed=%" PRId64 " dup lower48=%" PRId64 "\n",
                        (int64_t)seed, (int64_t)lower48);
                goto next;
            }
            int hn = ++HIT_COUNT;
            Pos spawn = estimateSpawn(&g, NULL);
            pthread_mutex_unlock(&HIT_LOCK);

            pthread_mutex_lock(&OUT_LOCK);
            printf("%" PRId64 "\tvil=%d\tfort=%d\tbast=%d\tspawn=%d,%d\n",
                   (int64_t)seed, vil, fort, bast, spawn.x, spawn.z);
            fflush(stdout);
            fprintf(stderr, "[HIT %d] seed=%" PRId64 " vil=%d fort=%d bast=%d "
                    "spawn=(%d,%d)\n", hn, (int64_t)seed, vil, fort, bast,
                    spawn.x, spawn.z);
            pthread_mutex_unlock(&OUT_LOCK);

            if (CFG.target_hits && hn >= CFG.target_hits) {
                STOP = 1;
                break;
            }
        }

    next:
        seed += stride;
        local_scanned++;
        if ((local_scanned & 0x3fff) == 0) {
            pthread_mutex_lock(&OUT_LOCK);
            SEEDS_SCANNED += 0x4000;
            double rate = (double)SEEDS_SCANNED / (double)(time(NULL)-T0+1);
            fprintf(stderr, "[t%d] scanned=%" PRIu64 " (%.0f/s) hits=%d\n",
                    ta->tid, SEEDS_SCANNED, rate, HIT_COUNT);
            pthread_mutex_unlock(&OUT_LOCK);
        }
    }
    pthread_mutex_lock(&OUT_LOCK);
    SEEDS_SCANNED += (local_scanned & 0x3fff);
    pthread_mutex_unlock(&OUT_LOCK);
    return NULL;
}

/* ---------------------------------------------------------------- main */

int main(int argc, char **argv) {
    const char *confpath = "uhc_seedfind.conf";
    if (argc > 1) confpath = argv[1];

    if (config_load(&CFG, confpath) < 0) {
        fprintf(stderr, "warning: could not open %s, using defaults\n", confpath);
        config_defaults(&CFG);
        resolve_biome_policy(&CFG);
    }
    if (argc > 2) CFG.target_hits = atoi(argv[2]);
    if (CFG.threads < 1) CFG.threads = 1;

    T0 = time(NULL);
    fprintf(stderr, "=== uhc_seedfind ===\n");
    fprintf(stderr, "mc=%d (%s) map=%dx%d core_r=%d edge=%d-%d\n",
            CFG.mc, mc2str(CFG.mc), 2*CFG.map_radius, 2*CFG.map_radius,
            CFG.core_radius, CFG.edge_inner, CFG.map_radius);
    fprintf(stderr, "villages>=%d fort>=%d bast>=%d\n",
            CFG.min_villages, CFG.min_fortresses, CFG.min_bastions);
    fprintf(stderr, "mid caps%%: desert<=%d ocean<=%d snow<=%d badlands<=%d edge_ban<=%d%%\n",
            CFG.mid_desert_pct, CFG.mid_ocean_pct,
            CFG.mid_snow_pct, CFG.mid_badlands_pct, CFG.edge_ban_pct_max);
    fprintf(stderr, "scatter gate: perimeter bad<=%d%% max_run<=%d (lower48 dedup ON)\n",
            CFG.scatter_pct_max, CFG.scatter_max_run);
    fprintf(stderr, "threads=%d start=%" PRId64 " target_hits=%d\n",
            CFG.threads, (int64_t)CFG.start_seed, CFG.target_hits);
    fprintf(stderr, "--------------------\n");

    int nt = CFG.threads;
    pthread_t *th = malloc(sizeof(pthread_t) * nt);
    TArg *args = malloc(sizeof(TArg) * nt);
    for (int i = 0; i < nt; i++) { args[i].tid = i; pthread_create(&th[i], NULL, worker, &args[i]); }
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);

    double dt = (double)(time(NULL) - T0);
    fprintf(stderr, "=== done: %" PRIu64 " seeds in %.0fs (%.0f/s), %d hits ===\n",
            SEEDS_SCANNED, dt, dt>0?(double)SEEDS_SCANNED/dt:0, HIT_COUNT);
    free(th); free(args);
    return 0;
}
