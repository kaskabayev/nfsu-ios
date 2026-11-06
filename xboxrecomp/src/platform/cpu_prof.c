/*
 * cpu_prof.c -- opt-in sampling profiler, Apple arm64 only.
 * Enabled by RECOMP_PROF=1. Called from cpu_report_start().
 *
 * One detached thread ("cpu-prof"). Every tick it looks at each thread of the
 * process. A thread that is running is suspended, its pc, lr and frame-pointer
 * chain are read, and the thread is resumed at once. Only ONE thread is
 * suspended at a time. While a thread is suspended the sampler calls only
 * thread_get_state() and reads the stack of that thread. It takes no lock and
 * allocates nothing. All other work (symbols, counting, printing) is done
 * after thread_resume().
 *
 * Symbols come from the Mach-O symbol tables of the main executable and of
 * MoltenVK (read once at start). Other images use dladdr().
 *
 * Every RECOMP_PROF_S seconds the profile goes to stderr, each line with the
 * prefix "[prof] ". Percent values are "% of a core": count / ticks.
 *
 * Keys: RECOMP_PROF (on, not "0"), RECOMP_PROF_HZ (default 250, 50..1000),
 * RECOMP_PROF_S (default 30, 5..600).
 */
#include "cpu_report.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>

#if defined(__APPLE__) && defined(__arm64__)

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <pthread/qos.h>

#define PF_MAX_THREADS  256
#define PF_MAX_FRAMES   32
#define PF_MAX_GROUPS   32          /* the last one is "other" */
#define PF_LABEL_MAX    128         /* image labels; 0 exe, 1 MoltenVK, 2 "?" */
#define PF_EXT_MAX      4096        /* external functions + one placeholder per label */
#define PF_EXT_HASH_BITS 13
#define PF_CACHE_BITS   14          /* dladdr cache: frame address -> id */
#define PF_HASH_BITS    15          /* (group, id) -> counts */
#define PF_HASH_SLOTS   (1u << PF_HASH_BITS)
#define PF_ID_LIMIT     ((1u << 27) - 2u)
#define PF_ADDR_MASK    0x0000007FFFFFFFFFULL   /* 39-bit user VA: drops PAC bits */

/* ---- symbols ----------------------------------------------------------- */

struct pf_sym {
    uint64_t    addr;
    const char *name;               /* into the mapped string table */
};

struct pf_img {
    uint64_t       text_lo, text_hi;    /* slid __TEXT range; 0/0 = image absent */
    struct pf_sym *syms;
    uint32_t       n;
    uint32_t       base;                /* first function id */
    uint32_t       label;
    intptr_t       slide;
};

struct pf_ext {
    uint64_t    key;                /* dli_saddr; 0 for a placeholder */
    const char *name;               /* NULL for a placeholder */
    uint32_t    label;
};

static struct pf_img s_img[2];      /* 0 = main executable, 1 = MoltenVK */
static uint32_t      s_ext_base;
static struct pf_ext s_ext[PF_EXT_MAX];
static uint32_t      s_ext_n;
static uint16_t      s_ext_hash[1u << PF_EXT_HASH_BITS];  /* ext index, 0 = empty */
static const char   *s_labels[PF_LABEL_MAX];
static uint32_t      s_nlabels;

static struct { uint64_t key; uint32_t id; } s_cache[1u << PF_CACHE_BITS];
static uint32_t s_cache_n;

static char *(*s_demangle)(const char *, char *, size_t *, int *);

static int pf_sym_cmp(const void *a, const void *b)
{
    const struct pf_sym *x = a, *y = b;

    if (x->addr != y->addr)
        return x->addr < y->addr ? -1 : 1;
    return 0;
}

/* Reads the __text symbols of one image. */
static void pf_load_syms(struct pf_img *im, const struct mach_header_64 *mh, intptr_t slide)
{
    const struct load_command *lc;
    const struct segment_command_64 *linkedit = NULL;
    const struct symtab_command *st = NULL;
    uint32_t i, ord = 0, text_ord = 0, pass;
    uintptr_t lb;
    const struct nlist_64 *nl;
    const char *strtab;
    uint32_t cnt = 0;

    im->slide = slide;
    im->text_lo = im->text_hi = 0;
    im->syms = NULL;
    im->n = 0;

    lc = (const struct load_command *)(mh + 1);
    for (i = 0; i < mh->ncmds; i++) {
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            const struct section_64 *sec = (const struct section_64 *)(sg + 1);
            uint32_t j;

            if (strncmp(sg->segname, "__TEXT", 16) == 0) {
                im->text_lo = sg->vmaddr + (uint64_t)slide;
                im->text_hi = im->text_lo + sg->vmsize;
            } else if (strncmp(sg->segname, "__LINKEDIT", 16) == 0) {
                linkedit = sg;
            }
            for (j = 0; j < sg->nsects; j++) {
                ord++;
                if (strncmp(sec[j].segname, "__TEXT", 16) == 0 &&
                    strncmp(sec[j].sectname, "__text", 16) == 0)
                    text_ord = ord;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            st = (const struct symtab_command *)lc;
        }
        lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
    }
    if (!linkedit || !st || text_ord == 0 || text_ord > 255 || st->nsyms == 0)
        return;

    lb = (uintptr_t)slide + (uintptr_t)linkedit->vmaddr - (uintptr_t)linkedit->fileoff;
    nl = (const struct nlist_64 *)(lb + st->symoff);
    strtab = (const char *)(lb + st->stroff);

    for (pass = 0; pass < 2; pass++) {
        uint32_t k, w = 0;

        for (k = 0; k < st->nsyms; k++) {
            if ((nl[k].n_type & N_STAB) != 0 || (nl[k].n_type & N_TYPE) != N_SECT ||
                nl[k].n_sect != text_ord)
                continue;
            if (nl[k].n_un.n_strx == 0 || nl[k].n_un.n_strx >= st->strsize ||
                strtab[nl[k].n_un.n_strx] == 0)
                continue;
            if (pass == 1) {
                im->syms[w].addr = nl[k].n_value + (uint64_t)slide;
                im->syms[w].name = strtab + nl[k].n_un.n_strx;
            }
            w++;
        }
        if (pass == 0) {
            cnt = w;
            if (cnt == 0)
                return;
            im->syms = malloc((size_t)cnt * sizeof *im->syms);
            if (!im->syms)
                return;
        }
    }
    qsort(im->syms, cnt, sizeof *im->syms, pf_sym_cmp);
    {
        uint32_t r, w = 0;

        for (r = 0; r < cnt; r++)
            if (w == 0 || im->syms[r].addr != im->syms[w - 1].addr)
                im->syms[w++] = im->syms[r];
        im->n = w;
    }
}

static const char *pf_basename(const char *path)
{
    const char *s = strrchr(path, '/');

    return s ? s + 1 : path;
}

/* Index of the label for an image file name. Adds it when new. */
static uint32_t pf_label_for(const char *fname)
{
    const char *b = pf_basename(fname);
    uint32_t i;

    for (i = 0; i < s_nlabels; i++)
        if (i != 2 && strcmp(s_labels[i], b) == 0)
            return i;
    if (s_nlabels >= PF_LABEL_MAX)
        return 2;
    s_labels[s_nlabels] = b;
    s_ext[s_nlabels].key = 0;
    s_ext[s_nlabels].name = NULL;
    s_ext[s_nlabels].label = s_nlabels;
    return s_nlabels++;
}

static uint32_t pf_img_lookup(const struct pf_img *im, uint64_t a)
{
    uint32_t lo = 0, hi = im->n;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;

        if (im->syms[mid].addr <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return s_ext_base + im->label;      /* no symbol before it: "<image>?" */
    return im->base + lo - 1;
}

static uint32_t pf_ext_find_or_add(uint64_t key, const char *name, uint32_t label)
{
    uint32_t mask = (1u << PF_EXT_HASH_BITS) - 1u;
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> (64 - PF_EXT_HASH_BITS));

    for (;;) {
        uint16_t e = s_ext_hash[h];

        if (e == 0) {
            if (s_ext_n >= PF_EXT_MAX)
                return s_ext_base + label;
            s_ext[s_ext_n].key = key;
            s_ext[s_ext_n].name = name;
            s_ext[s_ext_n].label = label;
            s_ext_hash[h] = (uint16_t)s_ext_n;
            return s_ext_base + s_ext_n++;
        }
        if (s_ext[e].key == key)
            return s_ext_base + e;
        h = (h + 1) & mask;
    }
}

/* Runs dladdr(): never call it while a thread is suspended. */
static uint32_t pf_dladdr_id(uint64_t a)
{
    Dl_info di;
    uint32_t label;

    memset(&di, 0, sizeof di);
    if (!dladdr((const void *)(uintptr_t)a, &di) || !di.dli_fname)
        return s_ext_base + 2;
    label = pf_label_for(di.dli_fname);
    if (!di.dli_sname || !di.dli_saddr)
        return s_ext_base + label;
    return pf_ext_find_or_add((uint64_t)(uintptr_t)di.dli_saddr, di.dli_sname, label);
}

static uint32_t pf_resolve(uint64_t a)
{
    uint32_t mask = (1u << PF_CACHE_BITS) - 1u, h, id;

    if (a == 0)
        return s_ext_base + 2;
    if (a >= s_img[0].text_lo && a < s_img[0].text_hi)
        return pf_img_lookup(&s_img[0], a);
    if (a >= s_img[1].text_lo && a < s_img[1].text_hi)
        return pf_img_lookup(&s_img[1], a);

    h = (uint32_t)((a * 0x9E3779B97F4A7C15ULL) >> (64 - PF_CACHE_BITS));
    while (s_cache[h].key != 0) {
        if (s_cache[h].key == a)
            return s_cache[h].id;
        h = (h + 1) & mask;
    }
    id = pf_dladdr_id(a);
    if (s_cache_n < (mask + 1u) / 4u * 3u) {
        s_cache[h].key = a;
        s_cache[h].id = id;
        s_cache_n++;
    }
    return id;
}

static uint32_t pf_id_label(uint32_t id)
{
    if (id < s_img[0].n)
        return s_img[0].label;
    if (id < s_ext_base)
        return s_img[1].label;
    return s_ext[id - s_ext_base].label;
}

/* Raw name of a function id. *from_macho = 1 when the name has the Mach-O
 * leading '_' (nlist); dladdr already removes it. NULL = placeholder. */
static const char *pf_raw_name(uint32_t id, int *from_macho)
{
    *from_macho = 0;
    if (id < s_img[0].n) {
        *from_macho = 1;
        return s_img[0].syms[id].name;
    }
    if (id < s_img[0].n + s_img[1].n) {
        *from_macho = 1;
        return s_img[1].syms[id - s_img[0].n].name;
    }
    return s_ext[id - s_ext_base].name;
}

static void pf_pretty(uint32_t id, char *out, size_t cap)
{
    int macho;
    const char *raw = pf_raw_name(id, &macho);
    const char *s;
    char *dm = NULL;
    size_t n = 0;

    if (!raw) {
        uint32_t l = s_ext[id - s_ext_base].label;

        if (l == 2)
            snprintf(out, cap, "?");
        else
            snprintf(out, cap, "%s?", s_labels[l]);
        return;
    }
    s = raw;
    if (macho && s[0] == '_')
        s++;
    if (s[0] == '_' && s[1] == 'Z' && s_demangle) {
        int status = 0;

        dm = s_demangle(s, NULL, NULL, &status);
        if (dm && status == 0)
            s = dm;
    }
    /* Cut at the first '(' (the argument list). Keep "(anonymous namespace)"
     * and "operator()". Cap at 90 characters. */
    while (*s && n < 90 && n + 1 < cap) {
        if (strncmp(s, "(anonymous namespace)", 21) == 0) {
            size_t k;

            for (k = 0; k < 21 && n < 90 && n + 1 < cap; k++)
                out[n++] = *s++;
            continue;
        }
        if (*s == '(') {
            if (n >= 8 && memcmp(out + n - 8, "operator", 8) == 0 && s[1] == ')' && s[2] == '(') {
                out[n++] = *s++;
                if (n + 1 < cap)
                    out[n++] = *s++;
                continue;
            }
            break;
        }
        out[n++] = *s++;
    }
    out[n] = 0;
    free(dm);
}

/* ---- threads ----------------------------------------------------------- */

struct pf_thr {
    thread_t  port;
    uintptr_t lo, hi;               /* stack bounds; 0/0 = unknown */
    uint8_t   group;
    uint8_t   skip;
};

static struct pf_thr s_thr[PF_MAX_THREADS], s_thr_new[PF_MAX_THREADS];
static unsigned s_nthr;
static thread_t s_self;

static char     s_gname[PF_MAX_GROUPS][32];
static unsigned s_ngroups;          /* named groups; slot PF_MAX_GROUPS-1 is "other" */

static unsigned pf_group_for(const char *name)
{
    char tmp[32];
    unsigned i;

    if (!name[0])
        name = "unnamed";
    snprintf(tmp, sizeof tmp, "%s", name);
    for (i = 0; i < s_ngroups; i++)
        if (strcmp(s_gname[i], tmp) == 0)
            return i;
    if (s_ngroups >= PF_MAX_GROUPS - 1)
        return PF_MAX_GROUPS - 1;
    memcpy(s_gname[s_ngroups], tmp, sizeof tmp);
    return s_ngroups++;
}

/* Rebuilds the thread cache. No thread is suspended here. */
static void pf_refresh(void)
{
    thread_act_array_t list = NULL;
    mach_msg_type_number_t n = 0, i;
    unsigned nn = 0, k;

    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
        return;
    for (i = 0; i < n; i++) {
        struct pf_thr *t;
        pthread_t pt;
        char name[64];

        if (nn >= PF_MAX_THREADS) {
            mach_port_deallocate(mach_task_self(), list[i]);
            continue;
        }
        t = &s_thr_new[nn++];
        t->port = list[i];
        t->lo = t->hi = 0;
        t->skip = (list[i] == s_self);
        name[0] = 0;
        pt = pthread_from_mach_thread_np(list[i]);
        if (pt) {
            uintptr_t hi = (uintptr_t)pthread_get_stackaddr_np(pt);
            size_t sz = pthread_get_stacksize_np(pt);

            if (hi && sz && sz <= hi) {
                t->hi = hi;
                t->lo = hi - sz;
            }
            if (pthread_getname_np(pt, name, sizeof name) != 0)
                name[0] = 0;
            name[sizeof name - 1] = 0;
        }
        if (strcmp(name, "cpu-report") == 0 || strcmp(name, "cpu-prof") == 0)
            t->skip = 1;
        t->group = (uint8_t)pf_group_for(name);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof(thread_t));
    for (k = 0; k < s_nthr; k++)
        mach_port_deallocate(mach_task_self(), s_thr[k].port);
    memcpy(s_thr, s_thr_new, nn * sizeof s_thr[0]);
    s_nthr = nn;
}

/* ---- sampling ---------------------------------------------------------- */

/* Frame walk over raw memory. Called with the thread suspended: it must not
 * call anything. */
static unsigned pf_walk(uint64_t pc, uint64_t lr, uint64_t fp, uint64_t sp,
                        uintptr_t lo, uintptr_t hi, uint64_t *frames)
{
    unsigned n = 2, first = 1;

    frames[0] = pc & PF_ADDR_MASK;
    frames[1] = lr & PF_ADDR_MASK;
    if (sp > lo)
        lo = (uintptr_t)sp;         /* frames lie above sp; stay inside the live stack */
    while (n < PF_MAX_FRAMES && hi > lo && hi - lo >= 16 && fp >= lo && fp <= hi - 16 && (fp & 7) == 0) {
        uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0];
        uint64_t ret = ((const uint64_t *)(uintptr_t)fp)[1] & PF_ADDR_MASK;

        if (ret == 0)
            break;
        if (!(first && ret == frames[1]))
            frames[n++] = ret;
        first = 0;
        if (next <= fp)
            break;
        fp = next;
    }
    return n;
}

static unsigned pf_capture(const struct pf_thr *t, uint64_t *frames)
{
    arm_thread_state64_t st;
    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    unsigned n = 0;

    if (thread_suspend(t->port) != KERN_SUCCESS)
        return 0;
    if (thread_get_state(t->port, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS)
        n = pf_walk((uint64_t)arm_thread_state64_get_pc(st), (uint64_t)arm_thread_state64_get_lr(st),
                    (uint64_t)arm_thread_state64_get_fp(st), (uint64_t)arm_thread_state64_get_sp(st),
                    t->lo, t->hi, frames);
    thread_resume(t->port);
    return n;
}

/* ---- counting ---------------------------------------------------------- */

struct pf_cell {
    uint32_t key;                   /* ((group << 27) | id) + 1; 0 = empty */
    uint32_t self, incl;
};

static struct pf_cell s_cells[PF_HASH_SLOTS];
static uint32_t s_cells_used;
static uint32_t s_dropped;
static uint32_t s_gsamples[PF_MAX_GROUPS];
static uint32_t s_img_self[PF_LABEL_MAX];
static uint32_t s_total;

static struct pf_cell *pf_cell_get(uint32_t group, uint32_t id)
{
    uint32_t key, h;

    if (id > PF_ID_LIMIT)
        id = PF_ID_LIMIT;
    key = ((group << 27) | id) + 1u;
    h = (key * 2654435761u) >> (32 - PF_HASH_BITS);
    for (;;) {
        struct pf_cell *c = &s_cells[h];

        if (c->key == key)
            return c;
        if (c->key == 0) {
            if (s_cells_used >= PF_HASH_SLOTS / 10u * 9u)
                return NULL;
            c->key = key;
            s_cells_used++;
            return c;
        }
        h = (h + 1) & (PF_HASH_SLOTS - 1u);
    }
}

static void pf_account(unsigned group, const uint64_t *frames, unsigned n)
{
    uint32_t ids[PF_MAX_FRAMES], uniq[PF_MAX_FRAMES];
    unsigned i, j, nu = 0;
    struct pf_cell *c;

    for (i = 0; i < n; i++)
        ids[i] = pf_resolve(i == 0 || frames[i] == 0 ? frames[i] : frames[i] - 1);

    c = pf_cell_get(group, ids[0]);
    if (c)
        c->self++;
    else
        s_dropped++;
    s_gsamples[group]++;
    s_total++;
    s_img_self[pf_id_label(ids[0])]++;

    for (i = 0; i < n; i++) {
        if (i > 0 && frames[i] == 0)
            continue;
        for (j = 0; j < nu; j++)
            if (uniq[j] == ids[i])
                break;
        if (j == nu)
            uniq[nu++] = ids[i];
    }
    for (j = 0; j < nu; j++) {
        c = pf_cell_get(group, uniq[j]);
        if (c)
            c->incl++;
        else
            s_dropped++;
    }
}

/* ---- output ------------------------------------------------------------ */

struct pf_row {
    uint32_t cnt;
    uint32_t idx;
};

static int pf_row_cmp(const void *a, const void *b)
{
    const struct pf_row *x = a, *y = b;

    if (x->cnt != y->cnt)
        return x->cnt < y->cnt ? 1 : -1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

static void pf_add(char *buf, size_t cap, const char *fmt, ...)
{
    size_t len = strlen(buf);
    va_list ap;

    if (len + 1 >= cap)
        return;
    va_start(ap, fmt);
    vsnprintf(buf + len, cap - len, fmt, ap);
    va_end(ap);
}

static void pf_print_list(const char *tag, int use_incl, uint32_t ticks)
{
    struct pf_row *rows = malloc(PF_HASH_SLOTS * sizeof *rows);
    uint32_t i, nr = 0, shown;

    if (!rows)
        return;
    for (i = 0; i < PF_HASH_SLOTS; i++) {
        uint32_t v = use_incl ? s_cells[i].incl : s_cells[i].self;

        if (s_cells[i].key && v) {
            rows[nr].cnt = v;
            rows[nr].idx = i;
            nr++;
        }
    }
    qsort(rows, nr, sizeof *rows, pf_row_cmp);
    /* incl gets more rows: thread entry frames take one row per thread group */
    for (shown = 0; shown < nr && shown < (use_incl ? 80u : 40u); shown++) {
        uint32_t key = s_cells[rows[shown].idx].key - 1u;
        uint32_t group = key >> 27, id = key & ((1u << 27) - 1u);
        char nm[128];

        pf_pretty(id, nm, sizeof nm);
        fprintf(stderr, "[prof] %s %5.1f%% %s %s [%s]\n", tag,
                ticks ? 100.0 * (double)rows[shown].cnt / (double)ticks : 0.0,
                s_gname[group], nm, s_labels[pf_id_label(id)]);
    }
    free(rows);
}

static void pf_print_block(double secs, uint32_t ticks)
{
    char line[2048];
    struct pf_row g[PF_MAX_GROUPS], im[PF_LABEL_MAX];
    uint32_t i, ng = 0, nim = 0, rest = 0;
    double t = ticks ? (double)ticks : 1.0;

    line[0] = 0;
    pf_add(line, sizeof line, "[prof] %.1f s, %u ticks, %u samples (%.1f%% of a core); threads:",
           secs, ticks, s_total, 100.0 * (double)s_total / t);
    for (i = 0; i < PF_MAX_GROUPS; i++)
        if (s_gsamples[i]) {
            g[ng].cnt = s_gsamples[i];
            g[ng].idx = i;
            ng++;
        }
    qsort(g, ng, sizeof g[0], pf_row_cmp);
    for (i = 0; i < ng; i++)
        pf_add(line, sizeof line, "%s %s %.1f%%", i ? "," : "",
               s_gname[g[i].idx], 100.0 * (double)g[i].cnt / t);
    fprintf(stderr, "%s\n", line);

    line[0] = 0;
    pf_add(line, sizeof line, "[prof] images:");
    for (i = 0; i < s_nlabels; i++)
        if (s_img_self[i]) {
            im[nim].cnt = s_img_self[i];
            im[nim].idx = i;
            nim++;
        }
    qsort(im, nim, sizeof im[0], pf_row_cmp);
    for (i = 0; i < nim; i++) {
        if (i < 10)
            pf_add(line, sizeof line, "%s %s %.1f%%", i ? "," : "", s_labels[im[i].idx],
                   100.0 * (double)im[i].cnt / t);
        else
            rest += im[i].cnt;
    }
    pf_add(line, sizeof line, "%s rest %.1f%%", nim ? "," : "", 100.0 * (double)rest / t);
    fprintf(stderr, "%s\n", line);

    pf_print_list("self", 0, ticks);
    pf_print_list("incl", 1, ticks);
    if (s_dropped)
        fprintf(stderr, "[prof] dropped: %u (table full)\n", s_dropped);
}

static void pf_reset_block(void)
{
    memset(s_cells, 0, sizeof s_cells);
    s_cells_used = 0;
    s_dropped = 0;
    memset(s_gsamples, 0, sizeof s_gsamples);
    memset(s_img_self, 0, sizeof s_img_self);
    s_total = 0;
}

/* ---- the thread -------------------------------------------------------- */

static double pf_now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void pf_sleep_s(double s)
{
    struct timespec ts;

    if (s <= 0.0)
        return;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
        ;
}

static void pf_tick(void)
{
    unsigned k;

    for (k = 0; k < s_nthr; k++) {
        const struct pf_thr *t = &s_thr[k];
        thread_basic_info_data_t bi;
        mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
        uint64_t frames[PF_MAX_FRAMES];
        unsigned n;

        if (t->skip)
            continue;
        if (thread_info(t->port, THREAD_BASIC_INFO, (thread_info_t)&bi, &cnt) != KERN_SUCCESS)
            continue;
        if (bi.run_state != TH_STATE_RUNNING || (bi.flags & TH_FLAGS_IDLE))
            continue;
        n = pf_capture(t, frames);
        if (n > 0)
            pf_account(t->group, frames, n);
    }
}

static unsigned long long s_anchor_unslid;
static char s_anchor_name[128];

static void pf_init_symbols(void)
{
    uint32_t i, count = _dyld_image_count();
    int have_exe = 0, have_mvk = 0;
    const char *exe_name = "exe";
    uint64_t anchor;
    uint32_t aid;

    memset(s_img, 0, sizeof s_img);
    s_labels[0] = "exe";
    s_labels[1] = "MoltenVK";
    s_labels[2] = "?";
    s_nlabels = 3;
    for (i = 0; i < 3; i++) {
        s_ext[i].key = 0;
        s_ext[i].name = NULL;
        s_ext[i].label = i;
    }
    for (i = 0; i < count; i++) {
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        const char *name = _dyld_get_image_name(i);

        if (!mh || mh->magic != MH_MAGIC_64 || !name)
            continue;
        if (mh->filetype == MH_EXECUTE && !have_exe) {
            have_exe = 1;
            exe_name = pf_basename(name);
            s_labels[0] = exe_name;
            pf_load_syms(&s_img[0], mh, _dyld_get_image_vmaddr_slide(i));
        } else if (!have_mvk && strstr(name, "/MoltenVK.framework/MoltenVK")) {
            have_mvk = 1;
            pf_load_syms(&s_img[1], mh, _dyld_get_image_vmaddr_slide(i));
        }
    }
    s_img[0].label = 0;
    s_img[1].label = 1;
    s_img[0].base = 0;
    s_img[1].base = s_img[0].n;
    s_ext_base = s_img[0].n + s_img[1].n;
    s_ext_n = PF_LABEL_MAX;         /* 0..PF_LABEL_MAX-1: one placeholder per label */
    s_demangle = (char *(*)(const char *, char *, size_t *, int *))dlsym(RTLD_DEFAULT, "__cxa_demangle");

    anchor = (uint64_t)(uintptr_t)&cpu_report_start & PF_ADDR_MASK;
    aid = pf_resolve(anchor);
    pf_pretty(aid, s_anchor_name, sizeof s_anchor_name);
    s_anchor_unslid = (unsigned long long)((uintptr_t)&cpu_report_start - (uintptr_t)s_img[0].slide);
}

static unsigned pf_env_uint(const char *name, unsigned def, unsigned lo, unsigned hi)
{
    const char *e = getenv(name);
    long v;

    if (!e || !e[0])
        return def;
    v = strtol(e, NULL, 10);
    if (v < (long)lo)
        v = (long)lo;
    if (v > (long)hi)
        v = (long)hi;
    return (unsigned)v;
}

static void *pf_thread_main(void *arg)
{
    unsigned hz = (unsigned)((uintptr_t)arg & 0xFFFFu);
    unsigned blk = (unsigned)((uintptr_t)arg >> 16);
    double period = 1.0 / (double)hz, next, next_refresh, block_t0;
    uint32_t ticks = 0;

    xbox_thread_name("cpu-prof");
    /* Run above the game threads: a sampler preempted between suspend and
     * resume would leave the sampled thread stopped for a whole timeslice. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    snprintf(s_gname[PF_MAX_GROUPS - 1], sizeof s_gname[0], "other");
    s_self = mach_thread_self();        /* one right, kept for good */
    pf_init_symbols();
    fprintf(stderr, "[prof] on: %u Hz, %u s blocks; exe %u symbols, MoltenVK %u symbols; "
            "anchor cpu_report_start 0x%llx unslid -> %s\n",
            hz, blk, s_img[0].n, s_img[1].n, s_anchor_unslid, s_anchor_name);
    pf_refresh();
    block_t0 = pf_now_s();
    next = block_t0;
    next_refresh = block_t0 + 1.0;
    for (;;) {
        double now = pf_now_s();

        if (now >= next_refresh) {
            pf_refresh();
            next_refresh = now + 1.0;
        }
        pf_tick();
        ticks++;
        now = pf_now_s();
        if (now - block_t0 >= (double)blk) {
            pf_print_block(now - block_t0, ticks);
            pf_reset_block();
            ticks = 0;
            block_t0 = pf_now_s();
            next = block_t0;
        }
        next += period;
        now = pf_now_s();
        if (next < now - period)
            next = now;
        pf_sleep_s(next - now);
    }
    return NULL;
}

void cpu_prof_start(void)
{
    static int started;
    const char *e = getenv("RECOMP_PROF");
    unsigned hz, blk;
    pthread_t th;

    if (!e || !e[0] || strcmp(e, "0") == 0)
        return;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_SEQ_CST))
        return;
    hz = pf_env_uint("RECOMP_PROF_HZ", 250, 50, 1000);
    blk = pf_env_uint("RECOMP_PROF_S", 30, 5, 600);
    if (pthread_create(&th, NULL, pf_thread_main, (void *)(uintptr_t)((blk << 16) | hz)) == 0)
        pthread_detach(th);
    else
        __atomic_store_n(&started, 0, __ATOMIC_SEQ_CST);
}

#else /* not Apple arm64 */

void cpu_prof_start(void)
{
    static int warned;
    const char *e = getenv("RECOMP_PROF");

    if (!e || !e[0] || strcmp(e, "0") == 0)
        return;
    if (warned)
        return;
    warned = 1;
    fprintf(stderr, "[prof] not supported on this platform\n");
}

#endif
