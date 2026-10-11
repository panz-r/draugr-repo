#include "draugr/memento_filter.h"
#include "qf_block_index.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <assert.h>

static inline uint64_t splitmix64(uint64_t x)
{
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31; return x;
}

static inline uint64_t rank64(uint64_t w, uint64_t p) {
    uint64_t m = (p < 63) ? ((1ULL << (p+1))-1) : ~0ULL;
    return __builtin_popcountll(w & m);
}
static inline uint64_t select64(uint64_t w, uint64_t k) {
    uint64_t p = __builtin_popcountll(w);
    if (k==0||k>p) return 64;
    uint64_t lo=0,hi=63;
    while(lo<hi){uint64_t mid=lo+(hi-lo)/2;
        if((uint64_t)__builtin_popcountll(w & ((1ULL<<(mid+1))-1)) >= k) hi=mid; else lo=mid+1;}
    return lo;
}

static inline uint8_t slot_bits(const memento_filter_t *f) { return (uint8_t)(f->fp_bits+f->memento_bits); }
static inline uint64_t slot_fp(const memento_filter_t *f, uint64_t sv) { return (sv>>f->memento_bits) & ((1ULL<<f->fp_bits)-1); }
static inline uint64_t slot_mem(const memento_filter_t *f, uint64_t sv) { return sv & ((1ULL<<f->memento_bits)-1); }
static inline uint64_t encode_slot(const memento_filter_t *f, uint64_t fp, uint64_t mem) { return (fp<<f->memento_bits)|(mem & ((1ULL<<f->memento_bits)-1)); }

static inline uint64_t *occ_bits(memento_filter_t *f) { return (uint64_t*)(f+1); }
static inline const uint64_t *occ_bits_const(const memento_filter_t *f) { return (const uint64_t*)(f+1); }
static inline uint64_t *run_bits(memento_filter_t *f) { return (uint64_t*)(f+1)+f->num_blocks; }
static inline const uint64_t *run_bits_const(const memento_filter_t *f) { return (const uint64_t*)(f+1)+f->num_blocks; }
static inline uint64_t *phys_occ_bits(memento_filter_t *f) { return (uint64_t*)(f+1)+2*f->num_blocks; }
static inline const uint64_t *phys_occ_bits_const(const memento_filter_t *f) { return (const uint64_t*)(f+1)+2*f->num_blocks; }
static inline uint64_t *occ_index(memento_filter_t *f) { return (uint64_t*)(f+1)+3*f->num_blocks; }
static inline const uint64_t *occ_index_const(const memento_filter_t *f) { return (const uint64_t*)(f+1)+3*f->num_blocks; }
static inline uint64_t *run_index(memento_filter_t *f) { return occ_index(f)+(f->num_blocks+1); }
static inline const uint64_t *run_index_const(const memento_filter_t *f) { return occ_index_const(f)+(f->num_blocks+1); }
static inline uint8_t *off_array(memento_filter_t *f) { return (uint8_t*)(run_index(f)+(f->num_blocks+1)); }
static inline const uint8_t *off_array_const(const memento_filter_t *f) { return (const uint8_t*)(run_index_const(f)+(f->num_blocks+1)); }
static inline uint64_t meta_size(const memento_filter_t *f) { uint64_t t=f->num_blocks*(5*sizeof(uint64_t)+sizeof(uint8_t))+2*sizeof(uint64_t); return (t+7)&~7ULL; }
static inline uint64_t *slot_table(memento_filter_t *f) { return (uint64_t*)((uint8_t*)(f+1)+meta_size(f)); }
static inline const uint64_t *slot_table_const(const memento_filter_t *f) { return (const uint64_t*)((const uint8_t*)(f+1)+meta_size(f)); }

static inline uint64_t slot_get(const uint64_t *tbl, uint64_t idx, uint8_t sb, uint64_t mask) {
    uint64_t bp=idx*sb, wi=bp/64, bo=bp%64;
    uint64_t v=tbl[wi]>>bo;
    if(bo+sb>64) v|=tbl[wi+1]<<(64-bo);
    return v&mask;
}
static inline void slot_set(uint64_t *tbl, uint64_t idx, uint8_t sb, uint64_t mask, uint64_t v) {
    uint64_t bp=idx*sb, wi=bp/64, bo=bp%64;
    uint64_t m=mask<<bo;
    tbl[wi]=(tbl[wi]&~m)|((v&mask)<<bo);
    if(bo+sb>64){uint64_t m2=mask>>(64-bo); tbl[wi+1]=(tbl[wi+1]&~m2)|((v&mask)>>(64-bo));}
}

static inline bool test_bit(const uint64_t *bv, uint64_t pos) { return (bv[pos/64]>>(pos%64))&1ULL; }
static inline void set_bit(uint64_t *bv, uint64_t pos) { bv[pos/64]|=(1ULL<<(pos%64)); }
static inline void clear_bit(uint64_t *bv, uint64_t pos) { bv[pos/64]&=~(1ULL<<(pos%64)); }

/* Fenwick counts keep mutation repair local without adding metadata storage. */
static uint64_t rank_occ(const memento_filter_t *f, uint64_t pos)
{
    return qf_index_rank(occ_index_const(f), occ_bits_const(f), pos);
}

static uint64_t select_run(const memento_filter_t *f, uint64_t k)
{
    if (k == 0) return 0;
    const uint64_t *index = run_index_const(f);
    if (k > index[f->num_blocks]) return f->num_slots - 1;
    uint64_t block = qf_index_select(index, f->num_blocks, &k);
    return block * 64 + select64(run_bits_const(f)[block], k);
}

static uint64_t rank_select(const memento_filter_t *f, uint64_t q)
{
    uint64_t block = q / 64, base = block * 64;
    uint64_t offset = off_array_const(f)[block];
    if (offset == 255) return select_run(f, rank_occ(f, q));
    if (q == base) return base + offset;
    uint64_t remaining = rank64(occ_bits_const(f)[block], q - base - 1);
    uint64_t position = base + offset;
    const uint64_t *runs = run_bits_const(f);
    while (remaining) {
        if (++position >= f->num_slots) position = 0;
        uint64_t word = runs[position / 64] >> (position % 64);
        if (word) {
            position += (uint64_t)__builtin_ctzll(word);
            --remaining;
        } else {
            position = (position / 64 + 1) * 64 - 1;
        }
    }
    return position;
}

static inline bool slot_is_free(const memento_filter_t *f, uint64_t pos) { return !test_bit(phys_occ_bits_const(f),pos); }
static inline void track_phys_occ(memento_filter_t *f, uint64_t pos) { phys_occ_bits(f)[pos/64]|=(1ULL<<(pos%64)); }
static inline void move_phys_occ(memento_filter_t *f, uint64_t src, uint64_t dst) {
    uint64_t *p=phys_occ_bits(f);
    if(p[src/64]&(1ULL<<(src%64))){p[dst/64]|=(1ULL<<(dst%64));p[src/64]&=~(1ULL<<(src%64));}
}

/* Include the logical owner's block: displacement can put its changed run
 * end in a later physical block. */
static void update_block_offset(memento_filter_t *f, uint64_t block)
{
    uint64_t offset = 0;
    if (occ_bits_const(f)[block]) {
        uint64_t rank = qf_index_prefix(occ_index_const(f), block) + 1;
        uint64_t end = select_run(f, rank);
        uint64_t base = block * 64;
        offset = end < base ? 0 : end - base;
    }
    off_array(f)[block] = (uint8_t)(offset > 254 ? 255 : offset);
}

/* Physical run-end movement invalidates offsets of the corresponding logical
 * owners, which can precede the changed physical words. Skip empty owner words
 * through the occupied index rather than scanning the allocation. */
static void update_owner_offsets(memento_filter_t *f, uint64_t first, uint64_t last)
{
    uint64_t rank = first
        ? qf_index_rank(run_index_const(f), run_bits_const(f), first - 1) + 1
        : 1;
    uint64_t end_rank = qf_index_rank(run_index_const(f), run_bits_const(f), last);
    while (rank <= end_rank) {
        uint64_t local_rank = rank;
        uint64_t block = qf_index_select(occ_index_const(f), f->num_blocks, &local_rank);
        update_block_offset(f, block);
        rank = qf_index_prefix(occ_index_const(f), block + 1) + 1;
    }
}

static void update_indexes(memento_filter_t *f, uint64_t quotient,
                           uint64_t first, uint64_t last)
{
    if (f->num_blocks == 1) {
        uint64_t occupied = occ_bits_const(f)[0], runs = run_bits_const(f)[0];
        occ_index(f)[1] = (uint64_t)__builtin_popcountll(occupied);
        run_index(f)[1] = (uint64_t)__builtin_popcountll(runs);
        assert(!occupied || runs);
        off_array(f)[0] = occupied ? (uint8_t)__builtin_ctzll(runs) : 0;
        return;
    }
    qf_index_refresh(occ_index(f), occ_bits_const(f), f->num_blocks,
                     quotient / 64, quotient / 64);
    if (first <= last) {
        qf_index_refresh(run_index(f), run_bits_const(f), f->num_blocks,
                         first / 64, last / 64);
        update_owner_offsets(f, first, last);
    } else {
        qf_index_refresh(run_index(f), run_bits_const(f), f->num_blocks,
                         first / 64, f->num_blocks - 1);
        qf_index_refresh(run_index(f), run_bits_const(f), f->num_blocks,
                         0, last / 64);
        update_owner_offsets(f, first, f->num_slots - 1);
        update_owner_offsets(f, 0, last);
    }
    update_block_offset(f, quotient / 64);
}

/* The preceding run end is normally in this word or its neighbor. Sparse
 * gaps use the index instead of scanning empty words across the allocation. */
static uint64_t previous_run_start(const memento_filter_t *f, uint64_t end)
{
    const uint64_t *runs = run_bits_const(f);
    uint64_t block = end / 64;
    uint64_t word = runs[block] & ((UINT64_C(1) << (end % 64)) - 1);
    if (word) return block * 64 + 64 - (uint64_t)__builtin_clzll(word);
    if (!block) return 0;
    --block;
    word = runs[block];
    if (word) return block * 64 + 64 - (uint64_t)__builtin_clzll(word);
    uint64_t rank = qf_index_prefix(run_index_const(f), block);
    return rank ? select_run(f, rank) + 1 : 0;
}

static bool find_run(const memento_filter_t *f, uint64_t q,
                     uint64_t *start, uint64_t *end)
{
    /* A run ending at physical slot q can belong to an earlier quotient. */
    if (!test_bit(occ_bits_const(f), q)) return false;
    *end = rank_select(f, q);
    *start = previous_run_start(f, *end);
    return true;
}

typedef struct { uint64_t first_slot, num_slots, mem_count, len_slots, fp, m_min, m_max; } keepsake_box_t;

/* variable-length counter encoding */
static uint64_t decode_length(const memento_filter_t *f, uint64_t base, uint64_t *n_prime) {
    const uint64_t *tbl=slot_table_const(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask, ns=f->num_slots;
    uint64_t M_max=(1ULL<<f->memento_bits)-1;
    uint64_t slot=base%ns, sv=slot_get(tbl,slot,sb,mask), val=slot_mem(f,sv);
    if(val<M_max){*n_prime=val; return 1;}
    uint64_t k=0, pos=slot;
    while(val==M_max){k++;pos=(pos+1)%ns;sv=slot_get(tbl,pos,sb,mask);val=slot_mem(f,sv);}
    uint64_t result=0,bm=1;
    for(uint64_t d=0;d<=k;d++){if(d>0){pos=(pos+1)%ns;sv=slot_get(tbl,pos,sb,mask);val=slot_mem(f,sv);}result+=val*bm;bm*=M_max;}
    *n_prime=result; return k+(k+1);
}
static uint64_t encode_length(const memento_filter_t *f, uint64_t *tbl, uint64_t base, uint64_t n_prime) {
    uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask, ns=f->num_slots;
    uint64_t M_max=(1ULL<<f->memento_bits)-1;
    if(n_prime<M_max){slot_set(tbl,base%ns,sb,mask,encode_slot(f,0,n_prime));return 1;}
    uint64_t bm=M_max,k=0,tmp=n_prime;
    while(tmp>=bm){tmp/=bm;k++;}
    uint64_t dg[4]; tmp=n_prime;
    for(uint64_t d=0;d<=k&&d<4;d++){dg[d]=tmp%bm;tmp/=bm;}
    uint64_t slot=base%ns;
    for(uint64_t i=0;i<k;i++){slot_set(tbl,slot,sb,mask,encode_slot(f,0,M_max));slot=(slot+1)%ns;}
    for(uint64_t d=0;d<=k;d++){slot_set(tbl,slot,sb,mask,encode_slot(f,0,dg[d]));slot=(slot+1)%ns;}
    return k+(k+1);
}
static uint64_t len_slots_for(uint64_t n_prime, uint64_t M) {
    uint64_t M_max=(1ULL<<M)-1; if(n_prime<M_max)return 1;
    uint64_t k=0,tmp=n_prime,bm=M_max; while(tmp>=bm){tmp/=bm;k++;} return k+(k+1);
}

static bool scan_box(const memento_filter_t *f, uint64_t pos, keepsake_box_t *box, uint64_t *next_pos) {
    const uint64_t *tbl=slot_table_const(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask, ns=f->num_slots;
    if(!test_bit(phys_occ_bits_const(f),pos)){
        uint64_t sv=slot_get(tbl,pos,sb,mask);
        if(slot_fp(f,sv)==0)return false;
    }
    uint64_t sv0=slot_get(tbl,pos,sb,mask),fp0=slot_fp(f,sv0);
    if(fp0==0)return false;
    box->first_slot=pos; box->fp=fp0; box->m_min=slot_mem(f,sv0); box->len_slots=0;
    uint64_t next=(pos+1)%ns;
    if(test_bit(run_bits_const(f),pos)||!test_bit(phys_occ_bits_const(f),next)||next==pos){box->num_slots=1;box->mem_count=1;box->m_max=box->m_min;*next_pos=next;return true;}
    uint64_t sv1=slot_get(tbl,next,sb,mask),fp1=slot_fp(f,sv1);
    if(fp1>fp0){box->num_slots=1;box->mem_count=1;box->m_max=box->m_min;*next_pos=next;return true;}
    if(fp1==0){uint64_t third=(next+1)%ns; box->m_max=slot_mem(f,sv1);
        if(test_bit(phys_occ_bits_const(f),third)){uint64_t np;uint64_t ls=decode_length(f,third,&np);box->len_slots=ls;box->num_slots=2+ls+np;box->mem_count=2+np;}
        else{box->num_slots=2;box->mem_count=2;} *next_pos=(pos+box->num_slots)%ns; return true;}
    if(fp1<fp0){box->num_slots=1;box->mem_count=1;box->m_max=box->m_min;*next_pos=next;return true;}
    if(fp1==fp0){uint64_t third=(next+1)%ns;
        if(!test_bit(run_bits_const(f),next)&&test_bit(phys_occ_bits_const(f),third)&&slot_get(tbl,third,sb,mask)!=0&&slot_fp(f,slot_get(tbl,third,sb,mask))==0){box->m_max=slot_mem(f,sv1);uint64_t np;uint64_t ls=decode_length(f,third,&np);box->len_slots=ls;box->num_slots=2+ls+np;box->mem_count=2+np;*next_pos=(pos+box->num_slots)%ns;return true;}
        box->num_slots=2;box->mem_count=2;box->m_max=slot_mem(f,sv1);*next_pos=(third)%ns;return true;}
    return false;
}

static uint64_t memento_at(const memento_filter_t *f, const keepsake_box_t *box, uint64_t k) {
    if (k == 0) return box->m_min;
  if (k == box->mem_count - 1) return box->m_max;
    uint64_t slot=(box->first_slot+2+box->len_slots+k-1)%f->num_slots;
    return slot_mem(f,slot_get(slot_table_const(f),slot,slot_bits(f),f->slot_mask));
}

static inline void key_to_parts(uint64_t key, uint8_t mb, uint64_t *p, uint64_t *m) { uint64_t mask=(mb>=64)?~0ULL:((1ULL<<mb)-1); *m=key&mask; *p=key>>mb; }
static inline void hash_prefix(uint64_t prefix, uint8_t qb, uint8_t fpb, uint64_t ns, uint64_t *q, uint64_t *fp) { uint64_t h=splitmix64(prefix); *q=h&(ns-1); *fp=(h>>qb)&((1ULL<<fpb)-1); if(*fp==0)*fp=1; }

memento_filter_t *memento_filter_create(size_t cap, uint8_t fpb, uint8_t mb) {
    if (cap == 0) return NULL;
    if (fpb == 0) fpb = 8;
    if (mb == 0) mb = 8;
    if (fpb < 2) fpb = 2;
    if (fpb > 30) fpb = 30;
    if (mb < 1) mb = 1;
    if (mb > 30) mb = 30;
    uint64_t ns = 1;
    while (ns < cap) {
        if (ns > UINT64_MAX / 2) return NULL;
        ns <<= 1;
    }
    uint64_t nb=(ns+63)/64; ns=nb*64;
    uint8_t sb = (uint8_t)(fpb + mb);
    if (ns > (UINT64_MAX - 63) / sb || nb > (SIZE_MAX - 23) / 41) return NULL;
    uint64_t tsb = ns * sb, sw = (tsb + 63) / 64;
    if (sw > SIZE_MAX / sizeof(uint64_t)) return NULL;
    uint64_t raw=nb*(5*sizeof(uint64_t)+sizeof(uint8_t))+2*sizeof(uint64_t);
    uint64_t ms=(raw+7)&~7ULL, tb=sw*sizeof(uint64_t);
    if (ms > SIZE_MAX - sizeof(memento_filter_t) ||
        tb > SIZE_MAX - sizeof(memento_filter_t) - ms) return NULL;
    size_t total=sizeof(memento_filter_t)+ms+tb;
    memento_filter_t *f=(memento_filter_t*)malloc(total);
    if (!f) return NULL;
    f->num_slots = ns; f->num_blocks=nb; f->count=0; f->fp_bits=fpb; f->memento_bits=mb;
    {uint8_t qb=0;uint64_t t=ns;while(t>1){t>>=1;qb++;}f->quotient_bits=qb;}
    f->slot_mask=(1ULL<<sb)-1; memset(f+1,0,ms+tb); return f;
}
void memento_filter_destroy(memento_filter_t *f) { free(f); }
memento_filter_err_t memento_filter_reset(memento_filter_t *f) {
    if(!f)return MEMENTO_FILTER_ERR_INVALID_PARAM;
    uint8_t sb=slot_bits(f); uint64_t ms=meta_size(f), tsb=f->num_slots*sb, sw=(tsb+63)/64;
    memset(f+1,0,ms+sw*sizeof(uint64_t)); f->count=0; return MEMENTO_FILTER_OK;
}
/* Runs are rank-ordered in physical storage. A shift may not wrap a run
 * past the final slot, even when free space exists before its quotient. */
static bool gap_fits(const memento_filter_t *f, uint64_t position, uint64_t slots) {
    for (uint64_t i = position; i < f->num_slots; ++i)
        if (slot_is_free(f, i) && --slots == 0) return true;
    return false;
}

static uint64_t insert_slot(memento_filter_t *f, uint64_t position, uint64_t value) {
    uint64_t free_slot = position;
    while (!slot_is_free(f, free_slot)) ++free_slot;
    uint64_t *table = slot_table(f), *runs = run_bits(f);
    const uint8_t bits = slot_bits(f);
    for (uint64_t dst = free_slot; dst > position; --dst) {
        uint64_t src = dst - 1;
        slot_set(table, dst, bits, f->slot_mask, slot_get(table, src, bits, f->slot_mask));
        move_phys_occ(f, src, dst);
        if (test_bit(runs, src)) { set_bit(runs, dst); clear_bit(runs, src); }
    }
    slot_set(table, position, bits, f->slot_mask, value);
    track_phys_occ(f, position);
    return free_slot;
}

static memento_filter_err_t create_run(memento_filter_t *f, uint64_t q, uint64_t value) {
    uint64_t rank = rank_occ(f, q);
    uint64_t position = rank ? select_run(f, rank) + 1 : 0;
    if (position < q) position = q;
    if (!gap_fits(f, position, 1)) return MEMENTO_FILTER_ERR_FULL;
    uint64_t changed_end = insert_slot(f, position, value);
    set_bit(occ_bits(f), q);
    set_bit(run_bits(f), position);
    ++f->count;
    update_indexes(f, q, position, changed_end);
    return MEMENTO_FILTER_OK;
}

memento_filter_err_t memento_filter_insert(memento_filter_t *f, uint64_t key) {
    if (!f) return MEMENTO_FILTER_ERR_INVALID_PARAM;
    uint64_t prefix, mem, q, fp, start, end;
    key_to_parts(key, f->memento_bits, &prefix, &mem);
    hash_prefix(prefix, f->quotient_bits, f->fp_bits, f->num_slots, &q, &fp);
    if (!find_run(f, q, &start, &end))
        return create_run(f, q, encode_slot(f, fp, mem));
    uint64_t *table = slot_table(f);
    const uint8_t bits = slot_bits(f);
    uint64_t pos = start;
    while (pos <= end) {
        keepsake_box_t box;
        uint64_t next;
        if (!scan_box(f, pos, &box, &next)) { ++pos; continue; }
        if (box.fp == fp) {
            uint64_t lo = 0, hi = box.mem_count;
            while (lo < hi) {
                uint64_t mid = lo + (hi - lo) / 2;
                uint64_t value = memento_at(f, &box, mid);
                if (value == mem) return MEMENTO_FILTER_OK;
                if (value < mem) lo = mid + 1; else hi = mid;
            }
            uint64_t count = box.mem_count + 1;
            uint64_t length_slots = count > 2 ? len_slots_for(count - 2, f->memento_bits) : 0;
            uint64_t extra = count + length_slots - box.num_slots;
            uint64_t insert_at = pos + box.num_slots;
            /* Reserve every encoding slot before changing the endpoints. */
            if (!gap_fits(f, insert_at, extra)) return MEMENTO_FILTER_ERR_FULL;
            uint64_t changed_end = end;
            for (uint64_t i = 0; i < extra; ++i) {
                uint64_t shifted_end = insert_slot(f, insert_at, 0);
                if (shifted_end > changed_end) changed_end = shifted_end;
            }
            if (insert_at == end + 1) {
                clear_bit(run_bits(f), end);
                set_bit(run_bits(f), end + extra);
            }
            uint64_t minimum = lo == 0 ? mem : box.m_min;
            uint64_t maximum = lo == box.mem_count ? mem : box.m_max;
            /* Backward writes preserve every unread old interior record. */
            uint64_t first_changed = length_slots != box.len_slots || lo == 0 ? 1 : lo;
            if (first_changed > count - 2) first_changed = count - 2;
            for (uint64_t i = count - 2; i > 0 && i >= first_changed; --i) {
                uint64_t value = i == lo ? mem : memento_at(f, &box, i > lo ? i - 1 : i);
                slot_set(table, pos + 1 + length_slots + i, bits, f->slot_mask,
                         encode_slot(f, 0, value));
            }
            slot_set(table, pos, bits, f->slot_mask, encode_slot(f, fp, minimum));
            slot_set(table, pos + 1, bits, f->slot_mask,
                     encode_slot(f, count == 2 ? fp : 0, maximum));
            if (count > 2) encode_length(f, table, pos + 2, count - 2);
            ++f->count;
            update_indexes(f, q, insert_at < end ? insert_at : end, changed_end);
            return MEMENTO_FILTER_OK;
        }
        if (box.fp > fp) break;
        pos += box.num_slots;
    }
    if (!gap_fits(f, pos, 1)) return MEMENTO_FILTER_ERR_FULL;
    uint64_t changed_end = insert_slot(f, pos, encode_slot(f, fp, mem));
    if (pos == end + 1) {
        clear_bit(run_bits(f), end);
        set_bit(run_bits(f), pos);
    }
    ++f->count;
    update_indexes(f, q, pos < end ? pos : end, changed_end);
    return MEMENTO_FILTER_OK;
}

bool memento_filter_point_query(const memento_filter_t *f, uint64_t key) {
    if(!f||f->count==0) { return false; }
    uint64_t pfx,mem; key_to_parts(key,f->memento_bits,&pfx,&mem);
    uint64_t q,fp; hash_prefix(pfx,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);
    uint64_t rs,re; if(!find_run(f,q,&rs,&re)) { return false; }
    const uint64_t *tbl=slot_table_const(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask,ns=f->num_slots;
    uint64_t sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;
    for(uint64_t step=0;step<sl;){
        if(!test_bit(phys_occ_bits_const(f),pos)){
            uint64_t __sv=slot_get(tbl,pos,sb,mask);
            if(slot_fp(f,__sv)==0){pos=(pos+1)%ns;step++;continue;}
        }
        keepsake_box_t box; uint64_t nxt;
        if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}
        if(box.fp==fp){
            if(box.mem_count<=2){uint64_t s=box.first_slot;for(uint64_t i=0;i<box.num_slots;i++){uint64_t sv=slot_get(tbl,s,sb,mask);if((slot_fp(f,sv)==fp||slot_fp(f,sv)==0)&&slot_mem(f,sv)==mem)return true;s=(s+1)%ns;}return false;}
            uint64_t lo=0,hi=box.mem_count;while(lo<hi){uint64_t mid=lo+(hi-lo)/2,mv=memento_at(f,&box,mid);if(mv==mem)return true;if(mv<mem)lo=mid+1;else hi=mid;}return false;
        }
        if(box.fp>fp){step+=box.num_slots;pos=nxt;continue;}
        step+=box.num_slots;pos=nxt;
    }return false;
}

bool memento_filter_range_query(const memento_filter_t *f, uint64_t lower, uint64_t upper) {
    if (!f || f->count == 0) { return false; }
    if (lower > upper) { return false; }
    uint64_t pl,ml,pu,mu; key_to_parts(lower,f->memento_bits,&pl,&ml); key_to_parts(upper,f->memento_bits,&pu,&mu);
    if(pl==pu){uint64_t q,fp; hash_prefix(pl,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);uint64_t rs,re;if(!find_run(f,q,&rs,&re)) { return false; }
        const uint64_t *tbl=slot_table_const(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask,ns=f->num_slots;uint64_t sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;
        for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}
        if(box.fp==fp){if(box.mem_count<=2){uint64_t s=box.first_slot;for(uint64_t i=0;i<box.num_slots;i++){uint64_t sv=slot_get(tbl,s,sb,mask);uint64_t sf=slot_fp(f,sv),sm=slot_mem(f,sv);if(sf==fp||sf==0){if(sm>=ml&&sm<=mu)return true;}s=(s+1)%ns;}return false;}
        {uint64_t lo=0,hi=box.mem_count;while(lo<hi){uint64_t mid=lo+(hi-lo)/2;if(memento_at(f,&box,mid)<=mu)lo=mid+1;else hi=mid;}if(lo>0&&memento_at(f,&box,lo-1)>=ml)return true;}return false;}
        if(box.fp>fp){step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}return false;}
    if(pl+1==pu){
        {uint64_t q,fp; hash_prefix(pl,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);uint64_t rs,re;if(find_run(f,q,&rs,&re)){uint64_t ns=f->num_slots,sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;
        for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}
        if (box.fp == fp && box.m_max >= ml) return true;
        if (box.fp > fp) { step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}}}
        {uint64_t q,fp; hash_prefix(pu,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);uint64_t rs,re;if(find_run(f,q,&rs,&re)){uint64_t ns=f->num_slots,sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;
        for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}
        if (box.fp == fp && box.m_min <= mu) return true;
        if (box.fp > fp) { step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}}}return false;}
    {uint64_t q,fp;hash_prefix(pl,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);uint64_t rs,re;if(find_run(f,q,&rs,&re)){uint64_t ns=f->num_slots,sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}if(box.fp==fp&&box.m_max>=ml)return true;if(box.fp>fp){step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}}}
    {uint64_t q,fp;hash_prefix(pu,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);uint64_t rs,re;if(find_run(f,q,&rs,&re)){uint64_t ns=f->num_slots,sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}if(box.fp==fp&&box.m_min<=mu)return true;if(box.fp>fp){step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}}}
    for(uint64_t p=pl+1;p<pu;p++){uint64_t q2,fp2;hash_prefix(p,f->quotient_bits,f->fp_bits,f->num_slots,&q2,&fp2);uint64_t r2,e2;if(!find_run(f,q2,&r2,&e2))continue;uint64_t ns=f->num_slots,sl=(e2>=r2)?e2-r2+1:ns-r2+e2+1,pos=r2;for(uint64_t step=0;step<sl;){if(!test_bit(phys_occ_bits_const(f),pos)){pos=(pos+1)%ns;step++;continue;}keepsake_box_t box;uint64_t nxt;if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}if(box.fp==fp2)return true;if(box.fp>fp2){step+=box.num_slots;pos=nxt;continue;}step+=box.num_slots;pos=nxt;}}
    return false;
}

/* Repack only the affected box and its run suffix. The length slot disappears
 * when three mementos shrink to two; endpoints always carry the box header. */
static void delete_box_memento(memento_filter_t *f, const keepsake_box_t *box,
                               uint64_t removed, uint64_t quotient,
                               uint64_t run_begin, uint64_t run_end) {
    uint64_t *table = slot_table(f), *runs = run_bits(f);
    const uint64_t ns = f->num_slots, first = box->first_slot;
    const uint64_t count = box->mem_count - 1;
    const uint64_t length_slots = count > 2 ? len_slots_for(count - 2, f->memento_bits) : 0;
    const uint64_t slots = count + length_slots;
    const uint64_t gap = box->num_slots - slots;
    const uint8_t bits = slot_bits(f);
    uint64_t minimum = 0, maximum = 0;
    if (count) {
        minimum = memento_at(f, box, removed == 0 ? 1 : 0);
        maximum = memento_at(f, box, removed == count ? count - 1 : count);
    }
    uint64_t first_changed = length_slots != box->len_slots || removed == 0 ? 1 : removed;
    for (uint64_t i = first_changed; i + 1 < count; ++i) {
        uint64_t value = memento_at(f, box, i >= removed ? i + 1 : i);
        slot_set(table, (first + 1 + length_slots + i) % ns, bits,
                 f->slot_mask, encode_slot(f, 0, value));
    }
    if (count) slot_set(table, first, bits, f->slot_mask, encode_slot(f, box->fp, minimum));
    if (count > 1) slot_set(table, (first + 1) % ns, bits, f->slot_mask,
                            encode_slot(f, count == 2 ? box->fp : 0, maximum));
    if (count > 2) encode_length(f, table, (first + 2) % ns, count - 2);

    const uint64_t box_end = (first + box->num_slots - 1) % ns;
    const uint64_t suffix = (run_end + ns - box_end) % ns;
    for (uint64_t i = 0; i < suffix; ++i) {
        uint64_t src = (box_end + 1 + i) % ns;
        uint64_t dst = (src + ns - gap) % ns;
        slot_set(table, dst, bits, f->slot_mask, slot_get(table, src, bits, f->slot_mask));
        track_phys_occ(f, dst);
    }
    for (uint64_t i = 0; i < gap; ++i) {
        uint64_t slot = (run_end + ns - i) % ns;
        slot_set(table, slot, bits, f->slot_mask, 0);
        clear_bit(phys_occ_bits(f), slot);
    }
    clear_bit(runs, run_end);
    bool occupied = false;
    uint64_t last = run_begin;
    for (uint64_t slot = run_begin;; slot = (slot + 1) % ns) {
        if (!slot_is_free(f, slot)) { occupied = true; last = slot; }
        if (slot == run_end) break;
    }
    if (occupied) set_bit(runs, last);
    else clear_bit(occ_bits(f), quotient);
    --f->count;
    update_indexes(f, quotient, run_begin, run_end);
}

memento_filter_err_t memento_filter_delete(memento_filter_t *f, uint64_t key) {
    if (!f || !f->count) return MEMENTO_FILTER_ERR_NOT_FOUND;
    uint64_t prefix, mem, q, fp, start, end;
    key_to_parts(key, f->memento_bits, &prefix, &mem);
    hash_prefix(prefix, f->quotient_bits, f->fp_bits, f->num_slots, &q, &fp);
    if (!find_run(f, q, &start, &end))
        return MEMENTO_FILTER_ERR_NOT_FOUND;
    const uint64_t span = (end + f->num_slots - start) % f->num_slots + 1;
    uint64_t pos = start;
    for (uint64_t walked = 0; walked < span;) {
        keepsake_box_t box;
        uint64_t next;
        if (!scan_box(f, pos, &box, &next)) {
            pos = (pos + 1) % f->num_slots;
            ++walked;
            continue;
        }
        if (box.fp == fp) {
            uint64_t lo = 0, hi = box.mem_count;
            while (lo < hi) {
                uint64_t mid = lo + (hi - lo) / 2;
                uint64_t value = memento_at(f, &box, mid);
                if (value == mem) {
                    delete_box_memento(f, &box, mid, q, start, end);
                    return MEMENTO_FILTER_OK;
                }
                if (value < mem) lo = mid + 1; else hi = mid;
            }
            return MEMENTO_FILTER_ERR_NOT_FOUND;
        }
        walked += box.num_slots;
        pos = next;
    }
    return MEMENTO_FILTER_ERR_NOT_FOUND;
}

bool memento_filter_validate(const memento_filter_t *f) {
    if(!f) { return false; }
    const uint64_t *occ=occ_bits_const(f),*run=run_bits_const(f);uint64_t op=0,rp=0;
    for(uint64_t i=0;i<f->num_blocks;i++){op+=__builtin_popcountll(occ[i]);rp+=__builtin_popcountll(run[i]);}
    if(op!=rp)return false;
    for(uint64_t q=0;q<f->num_slots;q++){if(!test_bit(occ,q))continue;uint64_t rs,re;if(!find_run(f,q,&rs,&re))return false;if(re>=f->num_slots)return false;}
    return true;
}
size_t memento_filter_memory_bytes(const memento_filter_t *f) {
    if (!f) return 0;
    uint8_t sb=(uint8_t)(f->fp_bits+f->memento_bits);uint64_t ms=meta_size(f),tsb=f->num_slots*sb,sw=(tsb+63)/64;return sizeof(memento_filter_t)+ms+sw*sizeof(uint64_t);
}
double memento_filter_estimated_fpr(const memento_filter_t *f) {
    if (!f || f->count == 0) return 0.0;
    double load = (double)f->count / (double)f->num_slots;
    return load / (double)(1ULL << f->fp_bits);
}
