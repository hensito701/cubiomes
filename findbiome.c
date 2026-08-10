/*
 * findbiome.c -- command-line biome sampler and searcher for the cubiomes
 * fork with MC 26.2 support.
 *
 * Uses only the public library API (generator.h, biomes.h, util.h), so it
 * compiles against both the pristine upstream tree and the patched 26.2 fork.
 *
 * Modes:
 *   -l                    list every biome that exists for the target version
 *   -s <seed>             print the biome at one or more --pos positions
 *   --seed-range <a,b>    scan seeds, keeping those whose area contains every
 *                         --include biome and no --avoid biome
 *
 * Scan mode hot path: one Generator per worker thread, one genBiomes() range
 * pass per area per seed, zero per-cell allocations.
 */

#include "generator.h"
#include "biomes.h"
#include "util.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXID 256

enum
{
    OPT_SEED_RANGE = 1000,
    OPT_VERSION,
};

/* ------------------------------------------------------------------------ */
/* small dynamic containers                                                  */
/* ------------------------------------------------------------------------ */

typedef struct
{
    int *ids;
    int n, cap;
} IdList;

static void idlist_push(IdList *l, int id)
{
    int i;
    for (i = 0; i < l->n; i++)
        if (l->ids[i] == id)
            return;
    if (l->n == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->ids = (int *) realloc(l->ids, l->cap * sizeof(int));
        if (!l->ids)
        {
            fprintf(stderr, "findbiome: out of memory\n");
            exit(1);
        }
    }
    l->ids[l->n++] = id;
}

typedef struct
{
    int x, z;
} Pos2;

typedef struct
{
    Pos2 *p;
    int n, cap;
} PosList;

static void poslist_push(PosList *l, int x, int z)
{
    if (l->n == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 4;
        l->p = (Pos2 *) realloc(l->p, l->cap * sizeof(Pos2));
        if (!l->p)
        {
            fprintf(stderr, "findbiome: out of memory\n");
            exit(1);
        }
    }
    l->p[l->n].x = x;
    l->p[l->n].z = z;
    l->n++;
}

/* ------------------------------------------------------------------------ */
/* version and biome name handling                                           */
/* ------------------------------------------------------------------------ */

static int parse_mc(const char *s)
{
    int mc = str2mc(s);
    if (mc != MC_UNDEF)
        return mc;
    /* Aliases the pristine base library does not know yet. The library port
     * (Contract I1) inserts MC_26_1 and MC_26_2 immediately after
     * MC_1_21_WD, so the numeric value below is identical on both the
     * pristine and the patched tree. */
    if (!strcmp(s, "26.2") || !strcmp(s, "1.26.2"))
        return MC_1_21_WD + 2;
    if (!strcmp(s, "26.1") || !strcmp(s, "1.26.1"))
        return MC_1_21_WD + 1;
    if (!strcmp(s, "1.21.4"))   /* the Winter Drop release */
        return MC_1_21_WD;
    return MC_UNDEF;
}

/* Accepts a numeric biome id or a resource name such as "pale_garden". */
static int resolve_biome(int mc, const char *s)
{
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (*s && end && *end == '\0' && v >= 0 && v < MAXID)
        return (int) v;
    {
        int id;
        for (id = 0; id < MAXID; id++)
        {
            const char *name = biome2str(mc, id);
            if (name && !strcmp(name, s))
                return id;
        }
    }
    return none;
}

/* Parse a comma separated, repeatable list of biomes into 'out'. */
static int parse_biome_list(int mc, const char *arg, IdList *out)
{
    char *buf, *tok;
    buf = strdup(arg);
    if (!buf)
    {
        fprintf(stderr, "findbiome: out of memory\n");
        exit(1);
    }
    for (tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
    {
        int id = resolve_biome(mc, tok);
        if (id < 0)
        {
            fprintf(stderr, "findbiome: unknown biome '%s'\n", tok);
            free(buf);
            return -1;
        }
        idlist_push(out, id);
    }
    free(buf);
    return 0;
}

static uint64_t parse_u64(const char *s, char **endp)
{
    char *end;
    uint64_t v;
    errno = 0;
    if (s[0] == '-')            /* negative seeds wrap to the Java value */
        v = (uint64_t) strtoll(s, &end, 10);
    else
        v = strtoull(s, &end, 10);
    if (errno == ERANGE)
        end = NULL;             /* overflow -> invalid input */
    if (endp)
        *endp = end;
    return v;
}

/* ------------------------------------------------------------------------ */
/* help / version                                                            */
/* ------------------------------------------------------------------------ */

static void print_usage(FILE *fp)
{
    fprintf(fp,
"Usage: findbiome [options]\n"
"\n"
"Modes:\n"
"  -l, --list-biomes          list all biomes that exist for --mcversion\n"
"  -s, --seed <seed>          single seed: sample --pos at block level; with\n"
"                             -q/-a also verify the --pos area on the 4-block\n"
"                             biome grid (same semantics as --seed-range)\n"
"      --seed-range <a,b>     scan seeds a..b (inclusive), keeping those whose\n"
"                             area holds every --include and no --avoid biome\n"
"\n"
"Options:\n"
"  -m, --mcversion <ver>      MC version: \"26.2\", \"1.26.2\", \"1.21.4\",\n"
"                             \"1.21\", \"1.21.3\", \"1.20\", \"1.19.4\", ...\n"
"                             (default: newest version supported by the lib)\n"
"  -p, --pos <x,z>            sample position in blocks (default: 0,0;\n"
"                             repeatable for multiple positions)\n"
"  -d, --depth <y>            block Y for the biome sampler (default: 64 =\n"
"                             surface; use e.g. 8 for cave biomes). Filter\n"
"                             checks round down to the enclosing 4-block cell\n"
"                             (grid Y = y >> 2)\n"
"  -q, --include <b,...>      required biome(s), by name or numeric id\n"
"  -a, --avoid <b,...>        excluded biome(s), by name or numeric id\n"
"  -r, --radius <blocks>      square half-width around --pos checked in scan\n"
"                             mode (default: 64; biome grid step is 4 blocks)\n"
"  -n, --count <n>            stop after n matching seeds (default: 1)\n"
"  -t, --threads <n>          scan threads (default: min(8, nproc))\n"
"  -h, --help                 show this help and exit\n"
"      --version              print version information and exit\n"
"\n"
"Scan output: one line per matching seed and per --include biome:\n"
"  seed<TAB>pos_x,pos_z      (pos_x,pos_z = block center of the first cell\n"
"                             of that biome inside the checked area)\n"
"With no --include, matching seeds print as seed<TAB>-,-. Statistics are\n"
"written to stderr.\n"
"\n"
"Filter checks use the 4-block biome grid (the map cubiomes reports at 1:4,\n"
"scale used by finders and the viewer); -s without -q/-a samples exact blocks\n"
"at 1:1 and can differ from the grid at biome-cell edges.\n"
"\n"
"Examples:\n"
"  findbiome -l -m 26.2\n"
"  findbiome -s 12345 -p 0,0 -d 8\n"
"  findbiome --seed-range 0,100000 -q pale_garden -d 64 -m 26.2\n"
"  findbiome --seed-range 0,100000 -q sulfur_caves -d 8 -m 26.2\n"
"  findbiome -s 42 -a sulfur_caves -d 8 -r 128 -m 26.2   # verify seed 42\n"
"  # two-pass surface+cave filter: scan for pale_garden, then avoid\n"
"  # sulfur_caves on each hit at cave depth (one --depth per invocation)\n");
}

static void print_version(void)
{
    printf("cubiomes fork (hensito701) -- MC 26.2 support\n");
}

/* ------------------------------------------------------------------------ */
/* list and single-seed modes                                                */
/* ------------------------------------------------------------------------ */

static int list_biomes(int mc, const char *verstr)
{
    int id, n = 0;
    for (id = 0; id < MAXID; id++)
    {
        const char *name;
        if (!biomeExists(mc, id))
            continue;
        name = biome2str(mc, id);
        if (!name)
            continue;
        printf("%d\t%s\n", id, name);
        n++;
    }
    fprintf(stderr, "# %d biomes for %s\n", n, verstr);
    return 0;
}

static int single_seed(int mc, uint64_t seed, int depth, const PosList *pos)
{
    Generator g;
    int i;
    setupGenerator(&g, mc, 0);
    applySeed(&g, DIM_OVERWORLD, seed);
    for (i = 0; i < pos->n; i++)
    {
        int id = getBiomeAt(&g, 1, pos->p[i].x, depth, pos->p[i].z);
        const char *name = (id >= 0) ? biome2str(mc, id) : NULL;
        printf("%" PRIu64 "\t%d,%d\t%d\t%s\t%d\n", seed, pos->p[i].x,
            pos->p[i].z, depth, name ? name : "none", id);
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* scan mode                                                                 */
/* ------------------------------------------------------------------------ */

/* floor(x / 4) for any sign (C >> is not guaranteed to be arithmetic) */
static int fdiv4(int v)
{
    return v >= 0 ? v >> 2 : -((-v + 3) >> 2);
}

typedef struct
{
    int x, z, sx, sz;           /* area in biome cells (scale 1:4) */
} Area;

typedef struct
{
    uint64_t seed;
    int x, z;                   /* block position of the first matching cell */
    int inc;                    /* index into the include list, or -1 */
} Match;

typedef struct
{
    Generator g;
    int *cache;                 /* sized for the largest area */
    Area *areas;
    int nareas;
    int y4;                     /* biome-grid Y (block depth >> 2) */
    const IdList *inc, *avo;
    unsigned char inc_tab[MAXID], avo_tab[MAXID];
    uint64_t s0, s1;            /* inclusive seed range for this worker */
    int stride;
    int count;
    int *nmatches;              /* shared running match count */
    volatile int *stop;
    Match *m;
    int nm, cap;
    uint64_t scanned;
} Worker;

static void worker_push_match(Worker *w, Match mm)
{
    if (w->nm == w->cap)
    {
        w->cap = w->cap ? w->cap * 2 : 16;
        w->m = (Match *) realloc(w->m, w->cap * sizeof(Match));
        if (!w->m)
        {
            fprintf(stderr, "findbiome: out of memory\n");
            exit(1);
        }
    }
    w->m[w->nm++] = mm;
}

/* Apply 'seed' and test every area. On success fills out[0..ninc) with the
 * first matching cell of each include biome (taken from the first passing
 * area) and returns 1; otherwise returns 0. */
static int check_seed(Worker *w, uint64_t seed, Match *out)
{
    int a, c, j;
    applySeed(&w->g, DIM_OVERWORLD, seed);

    for (a = 0; a < w->nareas; a++)
    {
        const Area *ar = &w->areas[a];
        Range r = {4, ar->x, ar->z, ar->sx, ar->sz, w->y4, 1};
        int first[MAXID];
        int missing = w->inc->n;
        int ok = 1;
        int ncells = ar->sx * ar->sz;

        for (j = 0; j < MAXID; j++)
            first[j] = -1;

        if (genBiomes(&w->g, w->cache, r) != 0)
            return 0;

        for (j = 0; j < ncells; j++)
        {
            int id = w->cache[j];
            if (id < 0 || id >= MAXID)
                continue;
            if (w->avo_tab[id])
            {
                ok = 0;
                break;
            }
            if (w->inc_tab[id] && first[id] < 0)
            {
                first[id] = j;
                missing--;
            }
        }
        if (!ok || missing > 0)
            continue;

        for (c = 0; c < w->inc->n; c++)
        {
            int cell = first[w->inc->ids[c]];
            out[c].seed = seed;
            out[c].x = (ar->x + cell % ar->sx) * 4 + 2;
            out[c].z = (ar->z + cell / ar->sx) * 4 + 2;
            out[c].inc = c;
        }
        return 1;
    }
    return 0;
}

static void *scan_worker(void *arg)
{
    Worker *w = (Worker *) arg;
    Match out[MAXID];
    uint64_t s = w->s0;

    while (s <= w->s1)
    {
        if (*w->stop)
            break;
        w->scanned++;
        if (check_seed(w, s, out))
        {
            __atomic_add_fetch(w->nmatches, 1, __ATOMIC_RELAXED);
            if (w->inc->n > 0)
            {
                int c;
                for (c = 0; c < w->inc->n; c++)
                    worker_push_match(w, out[c]);
            }
            else
            {
                Match mm = {s, 0, 0, -1};
                worker_push_match(w, mm);
            }
            if (*w->nmatches >= w->count)
                *w->stop = 1;
        }
        if (s > w->s1 - (uint64_t) w->stride)
            break;
        s += (uint64_t) w->stride;
    }
    return NULL;
}

static void worker_init(Worker *w, int mc, int y4, Area *areas, int nareas,
    const IdList *inc, const IdList *avo, uint64_t s0, uint64_t s1, int stride,
    int count, int *nmatches, volatile int *stop, int maxsx, int maxsz)
{
    int i;
    memset(w, 0, sizeof(*w));
    w->areas = areas;
    w->nareas = nareas;
    w->y4 = y4;
    w->inc = inc;
    w->avo = avo;
    w->s0 = s0;
    w->s1 = s1;
    w->stride = stride;
    w->count = count;
    w->nmatches = nmatches;
    w->stop = stop;
    for (i = 0; i < inc->n; i++)
        w->inc_tab[inc->ids[i]] = 1;
    for (i = 0; i < avo->n; i++)
        w->avo_tab[avo->ids[i]] = 1;
    setupGenerator(&w->g, mc, 0);
    applySeed(&w->g, DIM_OVERWORLD, s0);
    {
        Range rc = {4, 0, 0, maxsx, maxsz, y4, 1};
        w->cache = allocCache(&w->g, rc);
    }
    if (!w->cache)
    {
        fprintf(stderr, "findbiome: failed to allocate biome cache\n");
        exit(1);
    }
}

static int cmp_match(const void *a, const void *b)
{
    const Match *x = (const Match *) a, *y = (const Match *) b;
    if (x->seed < y->seed)
        return -1;
    if (x->seed > y->seed)
        return 1;
    return (x->inc > y->inc) - (x->inc < y->inc);
}

static int scan_seeds(int mc, const char *verstr, uint64_t s0, uint64_t s1,
    int depth, int radius, const PosList *pos, const IdList *inc,
    const IdList *avo, int count, int threads)
{
    int i, t;
    Area *areas;
    int maxsx = 0, maxsz = 0;
    Worker *w;
    pthread_t *thr;
    int nmatches = 0;
    volatile int stop = 0;
    int nthreads = threads;
    int y4 = depth >> 2;
    uint64_t scanned = 0;
    Match *all = NULL;
    int nm_all = 0, cap_all = 0;
    int found = 0, shown = 0;

    areas = (Area *) calloc(pos->n, sizeof(Area));
    if (!areas)
    {
        fprintf(stderr, "findbiome: out of memory\n");
        return 1;
    }
    for (i = 0; i < pos->n; i++)
    {
        int x1 = fdiv4(pos->p[i].x - radius);
        int x2 = fdiv4(pos->p[i].x + radius);
        int z1 = fdiv4(pos->p[i].z - radius);
        int z2 = fdiv4(pos->p[i].z + radius);
        areas[i].x = x1;
        areas[i].z = z1;
        areas[i].sx = x2 - x1 + 1;
        areas[i].sz = z2 - z1 + 1;
        if (areas[i].sx > maxsx)
            maxsx = areas[i].sx;
        if (areas[i].sz > maxsz)
            maxsz = areas[i].sz;
    }

    if (nthreads <= 0)          /* auto: min(8, nproc) */
    {
        int nproc;
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        nproc = (int) si.dwNumberOfProcessors;
#else
        long np = sysconf(_SC_NPROCESSORS_ONLN);
        nproc = (int) np;
#endif
        nthreads = (nproc > 0 && nproc < 8) ? nproc : 8;
    }
    if ((uint64_t) nthreads > s1 - s0 + 1)
        nthreads = (int) (s1 - s0 + 1);
    if (nthreads < 1)
        nthreads = 1;

    w = (Worker *) calloc(nthreads, sizeof(Worker));
    thr = (pthread_t *) malloc(nthreads * sizeof(pthread_t));
    if (!w || !thr)
    {
        fprintf(stderr, "findbiome: out of memory\n");
        return 1;
    }

    for (t = 0; t < nthreads; t++)
    {
        worker_init(&w[t], mc, y4, areas, pos->n, inc, avo,
            s0 + (uint64_t) t, s1, nthreads, count, &nmatches, &stop,
            maxsx, maxsz);
        if (pthread_create(&thr[t], NULL, scan_worker, &w[t]) != 0)
        {
            fprintf(stderr, "findbiome: failed to create thread %d\n", t);
            return 1;
        }
    }
    for (t = 0; t < nthreads; t++)
    {
        pthread_join(thr[t], NULL);
        scanned += w[t].scanned;
        for (i = 0; i < w[t].nm; i++)
        {
            if (nm_all == cap_all)
            {
                cap_all = cap_all ? cap_all * 2 : 64;
                all = (Match *) realloc(all, cap_all * sizeof(Match));
                if (!all)
                {
                    fprintf(stderr, "findbiome: out of memory\n");
                    return 1;
                }
            }
            all[nm_all++] = w[t].m[i];
        }
    }

    if (nm_all > 0)
    {
        qsort(all, nm_all, sizeof(Match), cmp_match);
        {
            uint64_t last = UINT64_MAX;
            for (i = 0; i < nm_all; i++)
            {
                if (all[i].seed != last)
                {
                    last = all[i].seed;
                    found++;
                }
                if (found > count)
                    break;
                if (all[i].inc < 0)
                    printf("%" PRIu64 "\t-,-\n", all[i].seed);
                else
                    printf("%" PRIu64 "\t%d,%d\n", all[i].seed, all[i].x, all[i].z);
                shown++;
            }
        }
    }
    fflush(stdout);
    fprintf(stderr, "# version %s, scanned %" PRIu64 " seeds (%d threads), "
        "%d matching seed(s), %d line(s) shown\n", verstr, scanned, nthreads,
        found, shown);

    for (t = 0; t < nthreads; t++)
    {
        free(w[t].cache);
        free(w[t].m);
    }
    free(areas);
    free(w);
    free(thr);
    free(all);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* main                                                                      */
/* ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    static const struct option longopts[] = {
        {"mcversion",  required_argument, NULL, 'm'},
        {"list-biomes", no_argument,      NULL, 'l'},
        {"seed",       required_argument, NULL, 's'},
        {"pos",        required_argument, NULL, 'p'},
        {"depth",      required_argument, NULL, 'd'},
        {"include",    required_argument, NULL, 'q'},
        {"avoid",      required_argument, NULL, 'a'},
        {"radius",     required_argument, NULL, 'r'},
        {"seed-range", required_argument, NULL, OPT_SEED_RANGE},
        {"count",      required_argument, NULL, 'n'},
        {"threads",    required_argument, NULL, 't'},
        {"help",       no_argument,       NULL, 'h'},
        {"version",    no_argument,       NULL, OPT_VERSION},
        {0, 0, 0, 0}
    };
    int mc = MC_NEWEST;
    const char *mcstr = NULL;
    const char *verstr;
    int do_list = 0;
    int have_seed = 0, have_range = 0;
    uint64_t seed = 0, rs0 = 0, rs1 = 0;
    int depth = 64;
    int radius = 64;
    int count = 1;
    int threads = 0;
    PosList pos = {0};
    IdList inc = {0}, avo = {0};
    int c, i;
    int have_pos = 0;

    /* Resolve the MC version before option parsing so -q/-a biome lists are
     * validated against the requested version, not the default MC_NEWEST. */
    for (i = 1; i < argc; i++)
    {
        if (!strncmp(argv[i], "--mcversion=", 12))
            mcstr = argv[i] + 12;
        else if (!strcmp(argv[i], "-m") || !strcmp(argv[i], "--mcversion"))
            mcstr = (i + 1 < argc) ? argv[i + 1] : NULL;
    }
    if (mcstr)
    {
        int v = parse_mc(mcstr);
        if (v != MC_UNDEF)
            mc = v;
    }

    while ((c = getopt_long(argc, argv, "m:ls:p:d:q:a:r:n:t:h",
            longopts, NULL)) != -1)
    {
        switch (c)
        {
        case 'm':
            mcstr = optarg;
            break;
        case 'l':
            do_list = 1;
            break;
        case 's':
        {
            char *end = NULL;
            seed = parse_u64(optarg, &end);
            if (!end || *end != '\0')
            {
                fprintf(stderr, "findbiome: invalid seed '%s'\n", optarg);
                return 1;
            }
            have_seed = 1;
            break;
        }
        case 'p':
        {
            char *end = NULL;
            long x = strtol(optarg, &end, 10);
            long z = (end && *end == ',') ? strtol(end + 1, &end, 10) : 0;
            if (!end || *end != '\0' || end == optarg)
            {
                fprintf(stderr,
                    "findbiome: invalid position '%s' (expected x,z)\n",
                    optarg);
                return 1;
            }
            poslist_push(&pos, (int) x, (int) z);
            have_pos = 1;
            break;
        }
        case 'd':
            depth = (int) strtol(optarg, NULL, 10);
            break;
        case 'q':
            if (parse_biome_list(mc, optarg, &inc) != 0)
                return 1;
            break;
        case 'a':
            if (parse_biome_list(mc, optarg, &avo) != 0)
                return 1;
            break;
        case 'r':
            radius = (int) strtol(optarg, NULL, 10);
            if (radius < 1)
            {
                fprintf(stderr, "findbiome: radius must be at least 1\n");
                return 1;
            }
            break;
        case OPT_SEED_RANGE:
        {
            char *end = NULL;
            rs0 = parse_u64(optarg, &end);
            if (!end || *end != ',')
            {
                fprintf(stderr,
                    "findbiome: invalid seed range '%s' (expected start,end)\n",
                    optarg);
                return 1;
            }
            rs1 = parse_u64(end + 1, NULL);
            if (rs1 < rs0)
            {
                fprintf(stderr, "findbiome: seed range end < start\n");
                return 1;
            }
            have_range = 1;
            break;
        }
        case 'n':
            count = (int) strtol(optarg, NULL, 10);
            if (count < 1)
            {
                fprintf(stderr, "findbiome: count must be at least 1\n");
                return 1;
            }
            break;
        case 't':
            threads = (int) strtol(optarg, NULL, 10);
            if (threads < 1)
            {
                fprintf(stderr, "findbiome: threads must be at least 1\n");
                return 1;
            }
            break;
        case 'h':
            print_usage(stdout);
            return 0;
        case OPT_VERSION:
            print_version();
            return 0;
        default:
            print_usage(stderr);
            return 1;
        }
    }

    if (!have_pos)
        poslist_push(&pos, 0, 0);   /* default position */

    if (mcstr)
    {
        mc = parse_mc(mcstr);
        if (mc == MC_UNDEF)
        {
            fprintf(stderr, "findbiome: unknown MC version '%s'\n", mcstr);
            return 1;
        }
    }
    verstr = mcstr ? mcstr : mc2str(mc);

    for (i = 0; i < inc.n; i++)
        if (!biomeExists(mc, inc.ids[i]))
            fprintf(stderr, "findbiome: warning: include biome %d does not "
                "exist for %s\n", inc.ids[i], verstr);
    for (i = 0; i < avo.n; i++)
        if (!biomeExists(mc, avo.ids[i]))
            fprintf(stderr, "findbiome: warning: avoid biome %d does not "
                "exist for %s\n", avo.ids[i], verstr);

    if (do_list)
    {
        int rc = list_biomes(mc, verstr);
        free(pos.p);
        free(inc.ids);
        free(avo.ids);
        return rc;
    }

    if (have_seed && have_range)
    {
        fprintf(stderr, "findbiome: -s/--seed and --seed-range are mutually "
            "exclusive\n");
        free(pos.p);
        free(inc.ids);
        free(avo.ids);
        return 1;
    }
    if (have_range)
    {
        int rc = scan_seeds(mc, verstr, rs0, rs1, depth, radius, &pos, &inc,
            &avo, count, threads);
        free(pos.p);
        free(inc.ids);
        free(avo.ids);
        return rc;
    }
    if (have_seed)
    {
        int rc;
        if (inc.n > 0 || avo.n > 0)
            rc = scan_seeds(mc, verstr, seed, seed, depth, radius, &pos,
                &inc, &avo, count, threads);
        else
            rc = single_seed(mc, seed, depth, &pos);
        free(pos.p);
        free(inc.ids);
        free(avo.ids);
        return rc;
    }

    print_usage(stderr);
    free(pos.p);
    free(inc.ids);
    free(avo.ids);
    return 1;
}
