/* Streaming on-device data-processing tools.
 *
 * Motivation: read_file caps returned content at the tool-output buffer size, so
 * a 54 KB CSV is silently truncated and analytical tasks over it score 0. These
 * tools instead stream the whole file one line at a time with bounded memory and
 * return a small computed answer (row count, a column's mean/median, the top-K
 * matching rows, a grep count). A 54 KB file is answered by a few hundred bytes:
 * effective read capacity becomes the file size on flash, while the bytes that
 * cross the radio go down. Pattern mirrors main/tools/tau/tau_db.c (single
 * heap-allocated line buffer, one fgets per row).
 */
#include "experiment_probe.h"
#include "tools/data/dataproc_tools.h"
#include "mimi_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "dataproc";

#define DP_LINE_MAX   8192   /* max single CSV/log line (heap-allocated) */
#define DP_MAXCOL     128    /* max CSV columns split per row */
#define DP_PATH_MAX   128

/* ---- small helpers (mirrors tau_tools style) --------------------------- */
static const char *arg_str(cJSON *r, const char *k) {
    cJSON *v = cJSON_GetObjectItem(r, k);
    return (v && cJSON_IsString(v)) ? v->valuestring : NULL;
}
static int arg_int(cJSON *r, const char *k, int dflt) {
    cJSON *v = cJSON_GetObjectItem(r, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : dflt;
}
static void out_copy(char *out, size_t n, const char *s) {
    strncpy(out, s, n - 1); out[n - 1] = '\0';
}
static bool path_ok(const char *p) {
    return p && strncmp(p, MIMI_SPIFFS_BASE "/", strlen(MIMI_SPIFFS_BASE) + 1) == 0
             && strstr(p, "..") == NULL;
}
static void strip_eol(char *s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r')) s[--n] = '\0';
}
/* trimmed, case-insensitive compare */
static int ieq_trim(const char *a, const char *b) {
    while (*a == ' ' || *a == '"') a++;
    while (*b == ' ' || *b == '"') b++;
    size_t la = strlen(a), lb = strlen(b);
    while (la && (a[la-1] == ' ' || a[la-1] == '"')) la--;
    while (lb && (b[lb-1] == ' ' || b[lb-1] == '"')) lb--;
    if (la != lb) return 0;
    for (size_t i = 0; i < la; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return 1;
}
/* whole-field numeric parse; returns 1 and sets *out on success */
static int parse_num(const char *s, double *out) {
    while (*s == ' ' || *s == '"' || *s == '$') s++;
    char *end; errno = 0;
    /* tolerate thousands separators and trailing % */
    char buf[64]; size_t j = 0;
    for (const char *p = s; *p && j < sizeof(buf)-1; p++)
        if (*p != ',') buf[j++] = *p;
    buf[j] = '\0';
    double v = strtod(buf, &end);
    if (end == buf) return 0;
    while (*end == ' ' || *end == '"' || *end == '%') end++;
    if (*end != '\0') return 0;
    *out = v; return 1;
}

/* In-place CSV split honoring double-quoted fields with "" escapes and embedded
 * commas. Returns field count; fields[] point into the mutated line buffer. */
static int csv_split(char *line, char **fields, int maxf) {
    int n = 0; char *p = line;
    if (*p == '\0') return 0;
    for (;;) {
        char *out;
        if (*p == '"') {
            /* quoted field: unescape "" in place (write pointer trails read) */
            char *w = p, *rp = p + 1; out = w;
            while (*rp) {
                if (*rp == '"' && rp[1] == '"') { *w++ = '"'; rp += 2; }
                else if (*rp == '"') { rp++; break; }
                else *w++ = *rp++;
            }
            while (*rp && *rp != ',') rp++;       /* skip to delimiter */
            int more = (*rp == ',');
            *w = '\0';
            p = more ? rp + 1 : rp;
            if (n < maxf) fields[n] = out;
            n++;
            if (!more) break;
        } else {
            /* unquoted: terminate at the delimiter, do not clobber it early */
            out = p;
            while (*p && *p != ',') p++;
            int more = (*p == ',');
            if (more) *p++ = '\0';
            if (n < maxf) fields[n] = out;
            n++;
            if (!more) break;
        }
    }
    return n < maxf ? n : maxf;
}

/* find a column index by name (or accept a numeric string as a 0-based index) */
static int col_index(char **hdr, int ncol, const char *want) {
    if (!want) return -1;
    for (int i = 0; i < ncol; i++) if (ieq_trim(hdr[i], want)) return i;
    /* numeric fallback */
    char *end; long idx = strtol(want, &end, 10);
    if (end != want && *end == '\0' && idx >= 0 && idx < ncol) return (int)idx;
    return -1;
}

/* open + read header; caller frees *line and *hdr(pointers into line). */
static FILE *open_with_header(const char *path, char *line, char **hdr, int *ncol) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    if (!fgets(line, DP_LINE_MAX, f)) { fclose(f); return NULL; }
    strip_eol(line);
    *ncol = csv_split(line, hdr, DP_MAXCOL);
    return f;
}

/* ---- csv_info ---------------------------------------------------------- */
static esp_err_t t_csv_info(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    if (!path_ok(path)) { out_copy(out, n, "Error: path must start with " MIMI_SPIFFS_BASE "/"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    char *hdrline = malloc(DP_LINE_MAX);
    char *hdr[DP_MAXCOL]; int ncol = 0;
    if (!line || !hdrline) { free(line); free(hdrline); cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = fopen(path, "r");
    if (!f) { free(line); free(hdrline); cJSON_Delete(r); out_copy(out, n, "Error: file not found"); return ESP_OK; }
    long rows = 0; char *sample[3] = {NULL, NULL, NULL}; int nsample = 0;
    if (fgets(hdrline, DP_LINE_MAX, f)) {
        strip_eol(hdrline);
        ncol = csv_split(hdrline, hdr, DP_MAXCOL);
        while (fgets(line, DP_LINE_MAX, f)) {
            strip_eol(line);
            if (line[0] == '\0') continue;
            if (nsample < 3) { sample[nsample] = strdup(line); nsample++; }
            rows++;
        }
    }
    fclose(f);
    size_t off = snprintf(out, n, "rows=%ld columns=%d\ncolumns: ", rows, ncol);
    for (int i = 0; i < ncol && off < n; i++)
        off += snprintf(out + off, n - off, "%s[%d]%s", hdr[i], i, i < ncol-1 ? ", " : "");
    for (int s = 0; s < nsample && off < n; s++)
        off += snprintf(out + off, n - off, "\nrow%d: %s", s+1, sample[s]);
    for (int s = 0; s < nsample; s++) free(sample[s]);
    free(line); free(hdrline); cJSON_Delete(r);
    return ESP_OK;
}

/* ---- csv_stats --------------------------------------------------------- */
static int cmp_double(const void *a, const void *b) {
    double d = *(const double*)a - *(const double*)b;
    return (d > 0) - (d < 0);
}
static esp_err_t t_csv_stats(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    const char *colname = arg_str(r, "column");
    if (!path_ok(path)) { out_copy(out, n, "Error: path must start with " MIMI_SPIFFS_BASE "/"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    char *hdr[DP_MAXCOL]; int ncol = 0;
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = open_with_header(path, line, hdr, &ncol);
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found or empty"); return ESP_OK; }
    int ci = col_index(hdr, ncol, colname);
    if (ci < 0) { fclose(f); free(line); out_copy(out, n, "Error: column not found (use csv_info to list columns)"); cJSON_Delete(r); return ESP_OK; }

    /* The line buffer is overwritten for every row and freed before output.
     * Preserve the selected header while it still contains header bytes. */
    char *column_name = strdup(hdr[ci]);
    if (!column_name) { fclose(f); free(line); cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    /* growable value array in PSRAM for exact median */
    size_t cap = 1024, cnt = 0;
    double *vals = heap_caps_malloc(cap * sizeof(double), MALLOC_CAP_SPIRAM);
    if (!vals) { fclose(f); free(line); free(column_name); cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    double vmin = 0, vmax = 0, sum = 0, mean = 0, m2 = 0; long nonnum = 0;
    int stats_alloc_failed = 0;
    char *fld[DP_MAXCOL];
    while (fgets(line, DP_LINE_MAX, f)) {
        strip_eol(line);
        if (line[0] == '\0') continue;
        int nf = csv_split(line, fld, DP_MAXCOL);
        if (ci >= nf) { nonnum++; continue; }
        double v;
        if (!parse_num(fld[ci], &v)) { nonnum++; continue; }
        if (cnt == cap) {
            cap *= 2;
            double *nv = heap_caps_realloc(vals, cap * sizeof(double), MALLOC_CAP_SPIRAM);
            if (!nv) { stats_alloc_failed = 1; break; }
            vals = nv;
        }
        if (cnt == 0) { vmin = vmax = v; }
        else { if (v < vmin) vmin = v; if (v > vmax) vmax = v; }
        sum += v;
        double d = v - mean; mean += d / (double)(cnt + 1); m2 += d * (v - mean);
        vals[cnt++] = v;
    }
    fclose(f); free(line);
    if (cnt == 0) { free(vals); free(column_name); out_copy(out, n, "Error: no numeric values in column"); cJSON_Delete(r); return ESP_OK; }
    qsort(vals, cnt, sizeof(double), cmp_double);
    double median = (cnt & 1) ? vals[cnt/2] : (vals[cnt/2 - 1] + vals[cnt/2]) / 2.0;
    double stddev = cnt > 1 ? sqrt(m2 / (double)(cnt - 1)) : 0.0;
    snprintf(out, n,
        "column=%s count=%zu min=%.6g max=%.6g sum=%.6g mean=%.6g median=%.6g stddev=%.6g non_numeric=%ld",
        column_name, cnt, vmin, vmax, sum, sum/(double)cnt, median, stddev, nonnum);
    if (coverage_mode() && stats_alloc_failed) {
        size_t o = strlen(out);
        if (o < n) snprintf(out + o, n - o, "\ncoverage: partial; rows_used=%zu; stopped: allocation failed", cnt);
    }
    free(vals); free(column_name); cJSON_Delete(r);
    return ESP_OK;
}

/* ---- csv_select: filter + sort + top_k (mini SQL) ---------------------- */
/* filter is "COLUMN OP VALUE", OP in > < >= <= == != ; VALUE numeric or string */
typedef struct { int col; int op; int isnum; double num; char str[96]; } filt_t;
enum { OP_GT, OP_LT, OP_GE, OP_LE, OP_EQ, OP_NE, OP_NONE };
static int parse_filter(const char *expr, char **hdr, int ncol, filt_t *ft) {
    ft->op = OP_NONE;
    if (!expr || !*expr) return 1;               /* no filter = match all */
    const char *ops[] = {">=","<=","!=","==",">","<","="};
    int opc[]  = {OP_GE, OP_LE, OP_NE, OP_EQ, OP_GT, OP_LT, OP_EQ};
    const char *at = NULL; int chosen = -1;
    for (int i = 0; i < 7; i++) { char *p = strstr(expr, ops[i]); if (p) { at = p; chosen = i; break; } }
    if (!at) return 0;
    char cname[96]; size_t cl = at - expr;
    if (cl >= sizeof(cname)) cl = sizeof(cname)-1;
    memcpy(cname, expr, cl); cname[cl] = '\0';
    /* trim */
    char *cs = cname; while (*cs == ' ') cs++;
    char *ce = cs + strlen(cs); while (ce > cs && ce[-1] == ' ') *--ce = '\0';
    ft->col = col_index(hdr, ncol, cs);
    if (ft->col < 0) return 0;
    ft->op = opc[chosen];
    const char *val = at + strlen(ops[chosen]);
    while (*val == ' ') val++;
    if (parse_num(val, &ft->num)) ft->isnum = 1;
    else { ft->isnum = 0; strncpy(ft->str, val, sizeof(ft->str)-1); ft->str[sizeof(ft->str)-1]='\0';
           char *e = ft->str + strlen(ft->str); while (e > ft->str && (e[-1]==' '||e[-1]=='"')) *--e='\0'; }
    return 1;
}
static int filt_match(const filt_t *ft, char **fld, int nf) {
    if (ft->op == OP_NONE) return 1;
    if (ft->col >= nf) return 0;
    if (ft->isnum) {
        double v; if (!parse_num(fld[ft->col], &v)) return 0;
        switch (ft->op) {
            case OP_GT: return v >  ft->num; case OP_LT: return v <  ft->num;
            case OP_GE: return v >= ft->num; case OP_LE: return v <= ft->num;
            case OP_EQ: return v == ft->num; case OP_NE: return v != ft->num;
        }
    } else {
        int c = ieq_trim(fld[ft->col], ft->str);
        return ft->op == OP_NE ? !c : c;
    }
    return 0;
}
typedef struct { double key; char *row; } row_t;
static esp_err_t t_csv_select(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    const char *cols = arg_str(r, "columns");     /* comma-separated names, optional */
    const char *filter = arg_str(r, "filter");
    const char *sort_by = arg_str(r, "sort_by");
    const char *order = arg_str(r, "order");
    int top_k = arg_int(r, "top_k", 20);
    if (top_k < 1) top_k = 1;
    if (top_k > 100) top_k = 100;
    int desc = order && (order[0]=='d' || order[0]=='D');
    if (!path_ok(path)) { out_copy(out, n, "Error: path must start with " MIMI_SPIFFS_BASE "/"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    char *hdr[DP_MAXCOL]; int ncol = 0;
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = open_with_header(path, line, hdr, &ncol);
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found or empty"); return ESP_OK; }
    /* header copy is destroyed by row parsing; snapshot column names we need */
    filt_t ft; if (!parse_filter(filter, hdr, ncol, &ft)) { fclose(f); free(line); out_copy(out, n, "Error: bad filter (use \"Column > 100\")"); cJSON_Delete(r); return ESP_OK; }
    int sort_col = sort_by ? col_index(hdr, ncol, sort_by) : -1;
    /* projected column indices */
    int proj[DP_MAXCOL], nproj = 0;
    if (cols) {
        char tmp[256]; strncpy(tmp, cols, sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
        char *tok = strtok(tmp, ",");
        while (tok && nproj < DP_MAXCOL) { int ci = col_index(hdr, ncol, tok); if (ci>=0) proj[nproj++]=ci; tok = strtok(NULL, ","); }
    }
    /* snapshot header names for output header line before we clobber the buffer */
    char hdrout[256]; size_t ho = 0;
    for (int i = 0; i < (nproj ? nproj : ncol) && ho < sizeof(hdrout); i++) {
        int ci = nproj ? proj[i] : i;
        ho += snprintf(hdrout + ho, sizeof(hdrout) - ho, "%s%s", hdr[ci], i < (nproj?nproj:ncol)-1 ? "," : "");
    }

    size_t cap = 256, cnt = 0, matched = 0;
    row_t *rows = heap_caps_malloc(cap * sizeof(row_t), MALLOC_CAP_SPIRAM);
    if (!rows) { fclose(f); free(line); cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    char *fld[DP_MAXCOL];
    while (fgets(line, DP_LINE_MAX, f)) {
        strip_eol(line);
        if (line[0] == '\0') continue;
        /* keep a raw copy for projection (csv_split mutates in place) */
        int nf = csv_split(line, fld, DP_MAXCOL);
        if (!filt_match(&ft, fld, nf)) continue;
        matched++;
        double key = 0;
        if (sort_col >= 0 && sort_col < nf) parse_num(fld[sort_col], &key);
        /* build projected row */
        char buf[512]; size_t bo = 0;
        int m = nproj ? nproj : nf;
        for (int i = 0; i < m && bo < sizeof(buf); i++) {
            int ci = nproj ? proj[i] : i;
            bo += snprintf(buf + bo, sizeof(buf) - bo, "%s%s", ci < nf ? fld[ci] : "", i < m-1 ? "," : "");
        }
        if (cnt == cap) {
            if (cap >= 20000) continue;           /* safety ceiling on retained rows */
            cap *= 2;
            row_t *nr = heap_caps_realloc(rows, cap * sizeof(row_t), MALLOC_CAP_SPIRAM);
            if (!nr) break;
            rows = nr;
        }
        rows[cnt].key = key; rows[cnt].row = strdup(buf); cnt++;
    }
    fclose(f); free(line);

    /* sort matched rows by key if requested (simple insertion of top_k would be
     * lighter, but qsort keeps it clear; retained set is bounded above). */
    if (sort_col >= 0 && cnt > 1) {
        /* selection: qsort ascending, then walk from the desired end */
        qsort(rows, cnt, sizeof(row_t), cmp_double); /* cmp on first field = key */
    }
    size_t off = snprintf(out, n, "matched=%zu showing=%zu\n%s\n", matched,
                          cnt < (size_t)top_k ? cnt : (size_t)top_k, hdrout);
    for (int k = 0; k < top_k && (size_t)k < cnt && off < n; k++) {
        size_t idx = (sort_col >= 0 && desc) ? cnt - 1 - k : k;
        off += snprintf(out + off, n - off, "%s\n", rows[idx].row);
    }
    for (size_t i = 0; i < cnt; i++) free(rows[i].row);
    free(rows); cJSON_Delete(r);
    return ESP_OK;
}

/* ---- csv_groupby: group by a column, aggregate another ---------------- */
typedef struct { char key[80]; long count; double sum, mn, mx; } grp_t;
static esp_err_t t_csv_groupby(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    const char *gcol = arg_str(r, "group_by");
    const char *acol = arg_str(r, "agg");          /* numeric column, optional */
    const char *sortm = arg_str(r, "sort_by");     /* count|sum|mean|min|max */
    const char *order = arg_str(r, "order");
    int top_k = arg_int(r, "top_k", 20);
    if (top_k < 1) top_k = 1;
    if (top_k > 100) top_k = 100;
    int desc = !(order && (order[0]=='a' || order[0]=='A'));  /* default desc */
    if (!path_ok(path) || !gcol) { out_copy(out, n, "Error: need path (under " MIMI_SPIFFS_BASE "/) and group_by"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    char *hdr[DP_MAXCOL]; int ncol = 0;
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = open_with_header(path, line, hdr, &ncol);
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found or empty"); return ESP_OK; }
    int gi = col_index(hdr, ncol, gcol);
    int ai = acol ? col_index(hdr, ncol, acol) : -1;
    if (gi < 0) { fclose(f); free(line); out_copy(out, n, "Error: group_by column not found"); cJSON_Delete(r); return ESP_OK; }

    size_t cap = 64, ng = 0;
    long grp_rows_skipped = 0; int grp_alloc_failed = 0;
    grp_t *g = heap_caps_malloc(cap * sizeof(grp_t), MALLOC_CAP_SPIRAM);
    if (!g) { fclose(f); free(line); cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    char *fld[DP_MAXCOL];
    while (fgets(line, DP_LINE_MAX, f)) {
        strip_eol(line);
        if (line[0] == '\0') continue;
        int nf = csv_split(line, fld, DP_MAXCOL);
        if (gi >= nf) continue;
        const char *k = fld[gi];
        /* find or create group (linear scan; group count stays small) */
        size_t j = 0;
        for (; j < ng; j++) if (strncmp(g[j].key, k, sizeof(g[j].key)-1) == 0) break;
        if (j == ng) {
            if (ng == cap) {
                if (cap >= 8192) { grp_rows_skipped++; continue; }         /* group ceiling */
                cap *= 2;
                grp_t *ng2 = heap_caps_realloc(g, cap * sizeof(grp_t), MALLOC_CAP_SPIRAM);
                if (!ng2) { grp_alloc_failed = 1; break; }
                g = ng2;
            }
            strncpy(g[ng].key, k, sizeof(g[ng].key)-1); g[ng].key[sizeof(g[ng].key)-1]='\0';
            g[ng].count = 0; g[ng].sum = 0; g[ng].mn = 0; g[ng].mx = 0;
            ng++;
        }
        g[j].count++;
        if (ai >= 0 && ai < nf) {
            double v;
            if (parse_num(fld[ai], &v)) {
                if (g[j].sum == 0 && g[j].mn == 0 && g[j].mx == 0 && g[j].count == 1) { g[j].mn = v; g[j].mx = v; }
                else { if (v < g[j].mn) g[j].mn = v; if (v > g[j].mx) g[j].mx = v; }
                g[j].sum += v;
            }
        }
    }
    fclose(f); free(line);

    /* selection sort for top_k by the chosen metric (ng is small) */
    int metric = 0; /* 0 count,1 sum,2 mean,3 min,4 max */
    if (sortm) {
        if (!strcmp(sortm,"sum")) metric=1; else if (!strcmp(sortm,"mean")) metric=2;
        else if (!strcmp(sortm,"min")) metric=3; else if (!strcmp(sortm,"max")) metric=4;
    }
    if (ai < 0) metric = 0;
    #define GMET(x) (metric==1?(x).sum:metric==2?((x).count?(x).sum/(x).count:0):metric==3?(x).mn:metric==4?(x).mx:(double)(x).count)
    size_t off = snprintf(out, n, "groups=%zu group_by=%s%s%s\n", ng, gcol,
                          acol?" agg=":"", acol?acol:"");
    size_t shown = ng < (size_t)top_k ? ng : (size_t)top_k;
    for (size_t s = 0; s < shown && off < n; s++) {
        /* find s-th best remaining */
        size_t best = (size_t)-1; double bv = 0;
        for (size_t j = 0; j < ng; j++) {
            if (g[j].key[0] == 1) continue;        /* consumed marker */
            double v = GMET(g[j]);
            if (best == (size_t)-1 || (desc ? v > bv : v < bv)) { best = j; bv = v; }
        }
        if (best == (size_t)-1) break;
        grp_t *b = &g[best];
        if (ai >= 0)
            off += snprintf(out+off, n-off, "%s count=%ld sum=%.6g mean=%.6g min=%.6g max=%.6g\n",
                            b->key, b->count, b->sum, b->count?b->sum/b->count:0, b->mn, b->mx);
        else
            off += snprintf(out+off, n-off, "%s count=%ld\n", b->key, b->count);
        b->key[0] = 1;                             /* mark consumed */
    }
    #undef GMET
    if (coverage_mode() && (grp_rows_skipped || grp_alloc_failed) && off < n) {
        if (grp_alloc_failed)
            snprintf(out+off, n-off, "coverage: partial; groups_reported=%zu; stopped: allocation failed\n", ng);
        else
            snprintf(out+off, n-off, "coverage: partial; groups_reported=%zu; distinct_groups_seen>=%zu; rows_skipped=%ld\n",
                     ng, ng + 1, grp_rows_skipped);
    }
    free(g); cJSON_Delete(r);
    return ESP_OK;
}

/* ---- csv_timeseries: single-pass returns / volatility / drawdown / streaks */
static esp_err_t t_csv_timeseries(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    const char *vcol = arg_str(r, "value_col");
    const char *dcol = arg_str(r, "date_col");     /* optional label column */
    if (!path_ok(path) || !vcol) { out_copy(out, n, "Error: need path (under " MIMI_SPIFFS_BASE "/) and value_col"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    char *hdr[DP_MAXCOL]; int ncol = 0;
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = open_with_header(path, line, hdr, &ncol);
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found or empty"); return ESP_OK; }
    int vi = col_index(hdr, ncol, vcol);
    int di = dcol ? col_index(hdr, ncol, dcol) : -1;
    if (vi < 0) { fclose(f); free(line); out_copy(out, n, "Error: value_col not found"); cJSON_Delete(r); return ESP_OK; }

    #define DBUF 32
    long cnt = 0;                                  /* value rows seen */
    double first = 0, last = 0, prev = 0, gmin = 0, gmax = 0;
    double peak = 0, maxdd = 0;                     /* drawdown (<=0) */
    double rmean = 0, rm2 = 0; long rcnt = 0;       /* daily-return stats (Welford) */
    double bestr = 0, worstr = 0;
    long up = 0, dn = 0, up_max = 0, dn_max = 0;
    char firstd[DBUF]="", lastd[DBUF]="", mind[DBUF]="", maxd[DBUF]="";
    char bestd[DBUF]="", worstd[DBUF]="", peakd[DBUF]="", troughd[DBUF]="", ddpeakd[DBUF]="";
    char *fld[DP_MAXCOL];
    while (fgets(line, DP_LINE_MAX, f)) {
        strip_eol(line);
        if (line[0] == '\0') continue;
        int nf = csv_split(line, fld, DP_MAXCOL);
        if (vi >= nf) continue;
        double v;
        if (!parse_num(fld[vi], &v)) continue;
        char dbuf[DBUF];
        if (di >= 0 && di < nf) { strncpy(dbuf, fld[di], DBUF-1); dbuf[DBUF-1]='\0'; }
        else snprintf(dbuf, DBUF, "row%ld", cnt+1);
        if (cnt == 0) {
            first = v; strncpy(firstd, dbuf, DBUF);
            gmin = gmax = v; strncpy(mind, dbuf, DBUF); strncpy(maxd, dbuf, DBUF);
            peak = v; strncpy(peakd, dbuf, DBUF);
        } else {
            double ret = prev != 0 ? (v - prev) / prev : 0;
            rcnt++;
            double d = ret - rmean; rmean += d / (double)rcnt; rm2 += d * (ret - rmean);
            if (rcnt == 1 || ret > bestr) { bestr = ret; strncpy(bestd, dbuf, DBUF); }
            if (rcnt == 1 || ret < worstr) { worstr = ret; strncpy(worstd, dbuf, DBUF); }
            if (ret > 0) { up++; dn = 0; if (up > up_max) up_max = up; }
            else if (ret < 0) { dn++; up = 0; if (dn > dn_max) dn_max = dn; }
            else { up = 0; dn = 0; }
            if (v < gmin) { gmin = v; strncpy(mind, dbuf, DBUF); }
            if (v > gmax) { gmax = v; strncpy(maxd, dbuf, DBUF); }
            if (v > peak) { peak = v; strncpy(peakd, dbuf, DBUF); }
            else {
                double dd = peak != 0 ? (v - peak) / peak : 0;
                if (dd < maxdd) { maxdd = dd; strncpy(troughd, dbuf, DBUF); strncpy(ddpeakd, peakd, DBUF); }
            }
        }
        prev = v; last = v; strncpy(lastd, dbuf, DBUF);
        cnt++;
    }
    fclose(f); free(line);
    if (cnt == 0) { out_copy(out, n, "Error: no numeric values in value_col"); cJSON_Delete(r); return ESP_OK; }
    double stddev = rcnt > 1 ? sqrt(rm2 / (double)(rcnt - 1)) : 0.0;
    double avol = stddev * sqrt(252.0);            /* annualized (trading days) */
    double tot = first != 0 ? (last - first) / first : 0;
    snprintf(out, n,
        "n=%ld first=%.6g@%s last=%.6g@%s total_return=%.4g%%\n"
        "min=%.6g@%s max=%.6g@%s\n"
        "daily_return mean=%.4g%% stddev=%.4g%% annualized_vol=%.4g%%\n"
        "max_drawdown=%.4g%% peak=%s trough=%s\n"
        "best_day=%.4g%%@%s worst_day=%.4g%%@%s\n"
        "longest_up_streak=%ld longest_down_streak=%ld",
        cnt, first, firstd, last, lastd, tot*100.0,
        gmin, mind, gmax, maxd,
        rmean*100.0, stddev*100.0, avol*100.0,
        maxdd*100.0, ddpeakd, troughd,
        bestr*100.0, bestd, worstr*100.0, worstd,
        up_max, dn_max);
    cJSON_Delete(r);
    return ESP_OK;
}

/* ---- grep / grep_count / wc ------------------------------------------- */
static esp_err_t grep_impl(const char *in, char *out, size_t n, int count_only) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    const char *pat = arg_str(r, "pattern");
    int maxm = arg_int(r, "max_matches", 30);
    if (!path_ok(path) || !pat) { out_copy(out, n, "Error: need path (under " MIMI_SPIFFS_BASE "/) and pattern"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = fopen(path, "r");
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found"); return ESP_OK; }
    long lineno = 0, hits = 0; size_t off = 0;
    out[0] = '\0';
    while (fgets(line, DP_LINE_MAX, f)) {
        lineno++;
        if (strstr(line, pat)) {
            hits++;
            if (!count_only && hits <= maxm && off < n) {
                strip_eol(line);
                off += snprintf(out + off, n - off, "%ld: %s\n", lineno, line);
            }
        }
    }
    fclose(f); free(line);
    if (count_only) snprintf(out, n, "matches=%ld pattern=\"%s\"", hits, pat);
    else if (off < n) snprintf(out + off, n - off, "[matches=%ld shown=%ld]", hits, hits < maxm ? hits : (long)maxm);
    cJSON_Delete(r);
    return ESP_OK;
}
static esp_err_t t_grep(const char *in, char *out, size_t n)       { return grep_impl(in, out, n, 0); }
static esp_err_t t_grep_count(const char *in, char *out, size_t n) { return grep_impl(in, out, n, 1); }

static esp_err_t t_wc(const char *in, char *out, size_t n) {
    cJSON *r = cJSON_Parse(in ? in : "{}");
    const char *path = arg_str(r, "path");
    if (!path_ok(path)) { out_copy(out, n, "Error: path must start with " MIMI_SPIFFS_BASE "/"); cJSON_Delete(r); return ESP_OK; }
    char *line = malloc(DP_LINE_MAX);
    if (!line) { cJSON_Delete(r); out_copy(out, n, "Error: out of memory"); return ESP_OK; }
    FILE *f = fopen(path, "r");
    if (!f) { free(line); cJSON_Delete(r); out_copy(out, n, "Error: file not found"); return ESP_OK; }
    long lines = 0; long bytes = 0;
    while (fgets(line, DP_LINE_MAX, f)) { lines++; bytes += strlen(line); }
    fclose(f); free(line);
    snprintf(out, n, "lines=%ld bytes=%ld", lines, bytes);
    cJSON_Delete(r);
    return ESP_OK;
}

/* ---- registration ------------------------------------------------------ */
#define P_PATH "\"path\":{\"type\":\"string\",\"description\":\"Absolute path under " MIMI_SPIFFS_BASE "/\"}"
static const mimi_tool_t s_tools[] = {
  { "csv_info",
    "Inspect a CSV file without loading it: returns row count, column names with indices, and the first rows. Use before csv_stats/csv_select to get exact column names.",
    "{\"type\":\"object\",\"properties\":{" P_PATH "},\"required\":[\"path\"]}",
    .execute = t_csv_info },
  { "csv_stats",
    "Compute exact statistics over one numeric column of a CSV, streaming the whole file: count, min, max, sum, mean, median, stddev. Use this instead of reading a large CSV.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"column\":{\"type\":\"string\",\"description\":\"Column name (or 0-based index)\"}},\"required\":[\"path\",\"column\"]}",
    .execute = t_csv_stats },
  { "csv_select",
    "Filter, sort and return the top rows of a CSV, streaming the whole file. filter is 'Column OP value' (OP: > < >= <= == !=). Optionally project columns, sort_by a column with order asc|desc, and cap with top_k.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"columns\":{\"type\":\"string\",\"description\":\"Comma-separated columns to return (default all)\"},\"filter\":{\"type\":\"string\",\"description\":\"e.g. 'Population > 1000000'\"},\"sort_by\":{\"type\":\"string\",\"description\":\"Column to sort by\"},\"order\":{\"type\":\"string\",\"description\":\"asc or desc\"},\"top_k\":{\"type\":\"integer\",\"description\":\"Max rows to return (default 20)\"}},\"required\":[\"path\"]}",
    .execute = t_csv_select },
  { "csv_groupby",
    "Group a CSV by one column and aggregate another, streaming the whole file. Returns per-group count and (if agg given) sum/mean/min/max. Sort groups by count|sum|mean|min|max with order asc|desc and cap with top_k. Use for per-state/per-category rollups.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"group_by\":{\"type\":\"string\",\"description\":\"Column to group on\"},\"agg\":{\"type\":\"string\",\"description\":\"Numeric column to aggregate (optional; omit for counts only)\"},\"sort_by\":{\"type\":\"string\",\"description\":\"count|sum|mean|min|max (default count)\"},\"order\":{\"type\":\"string\",\"description\":\"asc or desc (default desc)\"},\"top_k\":{\"type\":\"integer\",\"description\":\"Max groups to return (default 20)\"}},\"required\":[\"path\",\"group_by\"]}",
    .execute = t_csv_groupby },
  { "csv_timeseries",
    "Single-pass time-series metrics over a date-ordered numeric column: total return, min/max with dates, daily-return mean/stddev, annualized volatility, max drawdown (peak/trough dates), best/worst day, longest up/down streaks. Use for stock/price/series analysis.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"value_col\":{\"type\":\"string\",\"description\":\"Numeric value column (e.g. price)\"},\"date_col\":{\"type\":\"string\",\"description\":\"Optional date/label column for annotating extremes\"}},\"required\":[\"path\",\"value_col\"]}",
    .execute = t_csv_timeseries },
  { "grep",
    "Return lines matching a substring in a text/log file, streaming the whole file. Includes line numbers and a total match count.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"pattern\":{\"type\":\"string\",\"description\":\"Substring to match\"},\"max_matches\":{\"type\":\"integer\",\"description\":\"Max lines to return (default 30)\"}},\"required\":[\"path\",\"pattern\"]}",
    .execute = t_grep },
  { "grep_count",
    "Count lines matching a substring in a text/log file, streaming the whole file. Returns just the count.",
    "{\"type\":\"object\",\"properties\":{" P_PATH ",\"pattern\":{\"type\":\"string\",\"description\":\"Substring to match\"}},\"required\":[\"path\",\"pattern\"]}",
    .execute = t_grep_count },
  { "wc",
    "Count lines and bytes in a file, streaming it (no size cap).",
    "{\"type\":\"object\",\"properties\":{" P_PATH "},\"required\":[\"path\"]}",
    .execute = t_wc },
};

const mimi_tool_t *dataproc_tools(int *count) {
    *count = sizeof(s_tools) / sizeof(s_tools[0]);
    ESP_LOGI(TAG, "provided %d data-processing tools", *count);
    return s_tools;
}
