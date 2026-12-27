#include "trace.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRACE_INIT_CAP 4096U
#define TRACE_DEFAULT_DT_NS 50000000ULL

static uint64_t ms_to_ns(double ms)
{
    if (ms <= 0.0)
        return 0ULL;
    return (uint64_t)(ms * 1000000.0 + 0.5);
}

static void parse_comment(struct sim_trace *tr, const char *line)
{
    const char *p;

    if (strstr(line, "v2") != NULL)
        tr->is_v2 = 1;
    p = strstr(line, "seed=0x");
    if (p != NULL)
        tr->seed = strtoull(p + 7, NULL, 16);
    p = strstr(line, "tau_b_ms=");
    if (p != NULL)
        tr->tau_b_ms = atof(p + 9);
    p = strstr(line, "p_b=");
    if (p != NULL)
        tr->p_b = atof(p + 4);
    p = strstr(line, "p_g=");
    if (p != NULL)
        tr->p_g = atof(p + 4);
}

static int parse_v2_row(const char *line, struct sim_trace_slot *s)
{
    double t_ms;
    double dn_ms;
    double up_ms;
    int bd;
    int bu;

    if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%d,%d",
               &t_ms, &dn_ms, &up_ms, &s->p_dn, &s->p_up, &bd, &bu) < 7)
        return -1;
    s->t_ns = ms_to_ns(t_ms);
    s->dn_ns = ms_to_ns(dn_ms);
    s->up_ns = ms_to_ns(up_ms);
    s->blk_dn = bd ? 1U : 0U;
    s->blk_up = bu ? 1U : 0U;
    return 0;
}

static int parse_v1_row(const char *line, struct sim_trace_slot *s)
{
    int seq;
    int lost;
    double t_ms;
    double up_ms;
    double dn_ms;

    if (sscanf(line, "%d,%lf,%d,%lf,%lf", &seq, &t_ms, &lost, &up_ms, &dn_ms) < 5)
        return -1;
    s->t_ns = ms_to_ns(t_ms);
    s->up_ns = ms_to_ns(up_ms);
    s->dn_ns = ms_to_ns(dn_ms);
    s->legacy_lost = lost ? 1U : 0U;
    s->p_dn = lost ? 1.0 : 0.0;
    return 0;
}

static int grow_slots(struct sim_trace *tr, size_t *cap)
{
    struct sim_trace_slot *next;
    size_t new_cap;

    new_cap = (*cap) * 2U;
    next = (struct sim_trace_slot *)realloc(tr->slots, new_cap * sizeof(*next));
    if (!next)
        return -1;
    tr->slots = next;
    *cap = new_cap;
    return 0;
}

int sim_trace_load(struct sim_trace *tr, const char *path)
{
    FILE *fp;
    char line[512];
    size_t cap;
    uint64_t span;
    uint64_t dt_est;

    memset(tr, 0, sizeof(*tr));
    tr->p_b = 0.85;
    tr->p_g = 0.01;

    fp = fopen(path, "r");
    if (!fp)
        return -1;

    cap = TRACE_INIT_CAP;
    tr->slots = (struct sim_trace_slot *)malloc(cap * sizeof(*tr->slots));
    if (!tr->slots)
        goto fail;

    while (fgets(line, sizeof(line), fp)) {
        struct sim_trace_slot s;
        int rc;

        if (line[0] == '#') {
            parse_comment(tr, line);
            continue;
        }
        if (line[0] == '\n' || line[0] == '\r')
            continue;
        if (strncmp(line, "t_ms,", 5) == 0) {
            tr->is_v2 = 1;
            continue;
        }
        if (strncmp(line, "seq,", 4) == 0) {
            tr->is_v2 = 0;
            continue;
        }
        if (tr->n_slots >= cap && grow_slots(tr, &cap) != 0)
            goto fail;

        memset(&s, 0, sizeof(s));
        rc = tr->is_v2 ? parse_v2_row(line, &s) : parse_v1_row(line, &s);
        if (rc != 0)
            continue;
        tr->slots[tr->n_slots++] = s;
    }

    fclose(fp);
    fp = NULL;
    if (tr->n_slots < 2U)
        goto fail;

    if (tr->slots[tr->n_slots - 1U].t_ns > tr->slots[0].t_ns)
        span = tr->slots[tr->n_slots - 1U].t_ns - tr->slots[0].t_ns;
    else
        span = 0ULL;
    dt_est = span / (uint64_t)(tr->n_slots - 1U);
    if (dt_est == 0ULL)
        dt_est = TRACE_DEFAULT_DT_NS;
    tr->span_ns = span + dt_est;
    return 0;

fail:
    if (fp)
        fclose(fp);
    sim_trace_free(tr);
    return -1;
}

void sim_trace_free(struct sim_trace *tr)
{
    free(tr->slots);
    memset(tr, 0, sizeof(*tr));
}

const struct sim_trace_slot *sim_trace_lookup(const struct sim_trace *tr,
                                              size_t *cursor,
                                              uint64_t now_ns)
{
    uint64_t t_rel;
    size_t cur;

    if (!tr || tr->n_slots == 0U)
        return NULL;

    t_rel = now_ns;
    if (tr->span_ns > 0ULL && t_rel >= tr->span_ns)
        t_rel %= tr->span_ns;
    t_rel += tr->slots[0].t_ns;

    cur = *cursor;
    if (cur >= tr->n_slots || tr->slots[cur].t_ns > t_rel)
        cur = 0U;
    while (cur + 1U < tr->n_slots && tr->slots[cur + 1U].t_ns <= t_rel)
        cur++;
    *cursor = cur;
    return &tr->slots[cur];
}
