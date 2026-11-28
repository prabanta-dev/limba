/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Maurizio Cammalleri */
/*
 * const_mem.c - the loads that read a const global (doc/ir.md § 3.4).
 *
 * A const global never changes (§ 9.5, rule 6), and an address computed
 * by addr from p stays inside the object of p (rule 2): a load whose
 * address comes from gaddr of a const global, through addr, select and
 * block parameters, gives the same value wherever and whenever it runs.
 * No store, call or mem_* in between changes it, so gvn merges two of
 * them, licm takes one out of a loop and dce removes one nobody uses.
 *
 * Where it may run is another matter: a load outside every object is a
 * wrong module, and a load guarded by a check (the index of a table)
 * must not run before it. A load runs where it did not only when its
 * bytes are inside the global whatever its operands: an offset known, or
 * an index whose range is (a constant, a zext, an and, an lshr or a urem
 * of a constant). The others move only to where they would run anyway
 * (the prefix of a loop header, licm.c).
 *
 * Handles are left out: a load of a str or a ref takes a reference
 * (§ 12.2), an effect.
 */
#include "pass.h"

#include "common/xalloc.h"

#include <stdlib.h>

/* a load of a type that a const global may give again: a number or a
   pointer, not a handle */
static bool plain_load(const limba_inst *in)
{
    return (in->op == LIMBA_OP_LOAD || in->op == LIMBA_OP_LOADINV) &&
           (limba_type_is_int(in->type) || limba_type_is_float(in->type) ||
            in->type == LIMBA_T_PTR);
}

static bool const_gaddr(const limba_module *m, const limba_inst *in)
{
    return in->op == LIMBA_OP_GADDR && (uint64_t)in->imm < m->nglobals &&
           (m->globals[in->imm].flags & LIMBA_SYM_CONST);
}

/* a value that may hold an address inside a const global: what the
   search starts from, optimistically */
static bool candidate(const limba_module *m, const limba_inst *in,
                      const uint8_t *elig_block)
{
    switch (in->op) {
    case LIMBA_OP_GADDR:
        return const_gaddr(m, in);
    case LIMBA_OP_ADDR:
        return true;
    case LIMBA_OP_SELECT:
        return in->type == LIMBA_T_PTR;
    case LIMBA_OP_PARAM:
        return in->type == LIMBA_T_PTR && elig_block[in->block];
    default:
        return false;
    }
}

uint8_t *limba_const_addrs(const limba_module *m, const limba_func *f,
                           limba_edit *e)
{
    uint32_t n = f->ninsts, nb = f->nblocks;
    bool any = false;
    for (uint32_t i = 0; i < n && !any; i++)
        any = !e->dead[i] && const_gaddr(m, &f->insts[i]);
    if (!any)
        return NULL;

    /* the parameters known by their arguments: not those of the entry
       (the arguments of the call) nor of a handler (what the error edge
       brings) */
    uint8_t *elig = limba_xmalloc((size_t)nb + 1);
    for (uint32_t b = 0; b < nb; b++)
        elig[b] = b != 0;
    for (uint32_t b = 0; b < nb; b++) {
        uint32_t h = f->blocks[b].handler;
        if (h && h - 1 < nb)
            elig[h - 1] = 0;
    }

    uint8_t *ca = limba_xcalloc((size_t)n + 1, 1);
    for (uint32_t i = 0; i < n; i++)
        ca[i] = !e->dead[i] && candidate(m, &f->insts[i], elig);

    /* every (parameter, argument) of the jumps of the blocks alive */
    uint32_t *pairs = NULL, npairs = 0, cappairs = 0;
    for (uint32_t b = 0; b < nb; b++) {
        if (e->dead_block[b] || !f->blocks[b].ninsts)
            continue;
        const limba_block *bl = &f->blocks[b];
        const limba_inst *t = &f->insts[bl->insts[bl->ninsts - 1]];
        if (t->op != LIMBA_OP_BR && t->op != LIMBA_OP_CBR)
            continue; /* switch targets take no arguments */
        uint32_t k = t->first + (t->op == LIMBA_OP_CBR);
        for (int j = 0; j < (t->op == LIMBA_OP_CBR ? 2 : 1); j++) {
            limba_id to;
            uint32_t na;
            uint32_t a = limba_target(f, k, &to, &na);
            const limba_block *tb = &f->blocks[to];
            for (uint32_t q = 0; q < na && q < tb->nparams; q++) {
                uint32_t p = tb->insts[q];
                if (!ca[p])
                    continue;
                if (cappairs < npairs + 2) {
                    cappairs = cappairs ? 2 * cappairs : 64;
                    pairs = limba_xrealloc(pairs, cappairs, sizeof(uint32_t));
                }
                pairs[npairs++] = p;
                pairs[npairs++] = f->operands[a + q];
            }
            k = a + na;
        }
    }

    /* down to the largest set that holds: an address is in a const
       global when what it comes from is */
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 0; i < n; i++) {
            if (!ca[i])
                continue;
            const limba_inst *in = &f->insts[i];
            const uint32_t *o = f->operands + in->first;
            bool keep = true;
            if (in->op == LIMBA_OP_ADDR)
                keep = ca[limba_edit_resolve(e, o[0])];
            else if (in->op == LIMBA_OP_SELECT)
                keep = ca[limba_edit_resolve(e, o[1])] &&
                       ca[limba_edit_resolve(e, o[2])];
            if (!keep) {
                ca[i] = 0;
                changed = true;
            }
        }
        for (uint32_t k = 0; k < npairs; k += 2)
            if (ca[pairs[k]] && !ca[limba_edit_resolve(e, pairs[k + 1])]) {
                ca[pairs[k]] = 0;
                changed = true;
            }
    }
    free(pairs);
    free(elig);
    return ca;
}

bool limba_const_load(const limba_func *f, limba_edit *e, const uint8_t *ca,
                      const limba_inst *in)
{
    if (!ca || !plain_load(in))
        return false;
    uint32_t p = limba_edit_resolve(e, f->operands[in->first]);
    return p < f->ninsts && ca[p];
}

/* the range of integer value x, read with a sign: false if not known */
static bool range(const limba_func *f, limba_edit *e, uint32_t x, __int128 *lo,
                  __int128 *hi)
{
    const limba_inst *d = &f->insts[limba_edit_resolve(e, x)];
    unsigned bits = limba_type_bits(d->type);
    /* an i1 read with a sign is an open point (doc/ir.md § 18) */
    if (!limba_type_is_int(d->type) || bits < 2)
        return false;
    const uint32_t *o = f->operands + d->first;
    const limba_inst *a =
        d->nops > 0 ? &f->insts[limba_edit_resolve(e, o[0])] : NULL;
    const limba_inst *b =
        d->nops > 1 ? &f->insts[limba_edit_resolve(e, o[1])] : NULL;
    int64_t top = bits >= 64 ? INT64_MAX : (int64_t)((1ull << (bits - 1)) - 1);
    switch (d->op) {
    case LIMBA_OP_ICONST:
        *lo = *hi = limba_int_norm(d->imm, d->type);
        return true;
    case LIMBA_OP_ZEXT: {
        unsigned from = limba_type_bits(a->type);
        if (from >= bits)
            return false;
        *lo = 0;
        *hi = ((__int128)1 << from) - 1;
        return true;
    }
    case LIMBA_OP_AND: { /* with a constant from 0 up */
        const limba_inst *k = b->op == LIMBA_OP_ICONST   ? b
                              : a->op == LIMBA_OP_ICONST ? a
                                                         : NULL;
        if (!k || limba_int_norm(k->imm, d->type) < 0)
            return false;
        *lo = 0;
        *hi = limba_int_norm(k->imm, d->type);
        return true;
    }
    case LIMBA_OP_LSHR: { /* by a constant, modulo the width */
        if (b->op != LIMBA_OP_ICONST)
            return false;
        unsigned k = (unsigned)((uint64_t)b->imm % bits);
        if (!k)
            return false;
        *lo = 0;
        *hi = ((__int128)1 << (bits - k)) - 1;
        return true;
    }
    case LIMBA_OP_UREM: { /* by a constant from 1 up, read without a sign */
        if (b->op != LIMBA_OP_ICONST)
            return false;
        uint64_t c = (uint64_t)b->imm;
        if (bits < 64)
            c &= (1ull << bits) - 1;
        if (!c || c - 1 > (uint64_t)top)
            return false;
        *lo = 0;
        *hi = (__int128)(c - 1);
        return true;
    }
    default:
        return false;
    }
}

bool limba_const_load_inside(const limba_module *m, const limba_func *f,
                             limba_edit *e, const limba_inst *in)
{
    if (!plain_load(in))
        return false;
    /* the offset, as a range: p + i × scale + disp for each addr */
    __int128 lo = 0, hi = 0;
    const __int128 far = (__int128)1 << 100;
    const limba_inst *d =
        &f->insts[limba_edit_resolve(e, f->operands[in->first])];
    for (uint32_t steps = 0; d->op == LIMBA_OP_ADDR; steps++) {
        const uint32_t *o = f->operands + d->first;
        __int128 ilo, ihi;
        if (steps >= 64 || !range(f, e, o[1], &ilo, &ihi))
            return false;
        lo += ilo * d->imm + d->imm2; /* scale from 0 up */
        hi += ihi * d->imm + d->imm2;
        if (lo < -far || hi > far)
            return false;
        d = &f->insts[limba_edit_resolve(e, o[0])];
    }
    if (!const_gaddr(m, d))
        return false;
    uint32_t size = m->types[m->globals[d->imm].type].size;
    return lo >= 0 && hi + m->types[in->type].size <= size;
}
