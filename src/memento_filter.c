#include "draugr/memento_filter.h"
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
static inline uint64_t *occ_prefix(memento_filter_t *f) { return (uint64_t*)(f+1)+3*f->num_blocks; }
static inline const uint64_t *occ_prefix_const(const memento_filter_t *f) { return (const uint64_t*)(f+1)+3*f->num_blocks; }
static inline uint64_t *run_prefix(memento_filter_t *f) { return occ_prefix(f)+(f->num_blocks+1); }
static inline const uint64_t *run_prefix_const(const memento_filter_t *f) { return occ_prefix_const(f)+(f->num_blocks+1); }
static inline uint8_t *off_array(memento_filter_t *f) { return (uint8_t*)(run_prefix(f)+(f->num_blocks+1)); }
static inline const uint8_t *off_array_const(const memento_filter_t *f) { return (const uint8_t*)(run_prefix_const(f)+(f->num_blocks+1)); }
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

static uint64_t rank_occ(const memento_filter_t *f, uint64_t pos) {
    uint64_t block=pos/64, off=pos%64;
    return occ_prefix_const(f)[block]+rank64(occ_bits_const(f)[block],off);
}
static uint64_t select_run(const memento_filter_t *f, uint64_t k) {
    if(k==0) return 0;
    const uint64_t *rp=run_prefix_const(f), *run=run_bits_const(f);
    uint64_t nb=f->num_blocks;
    if(k>rp[nb]) return f->num_slots-1;
    uint64_t lo=0,hi=nb;
    while(lo<hi){uint64_t mid=lo+(hi-lo)/2; if(rp[mid]>=k)hi=mid; else lo=mid+1;}
    uint64_t block=lo-1;
    return block*64+select64(run[block],k-rp[block]);
}

static uint64_t rank_select(const memento_filter_t *f, uint64_t q) {
    uint64_t b=q/64, base=b*64, ov=off_array_const(f)[b];
    if(ov==255) return select_run(f,rank_occ(f,q));
    if(q==base) return q+ov;
    uint64_t rkb=(base>0)?rank_occ(f,base-1):0;
    uint64_t rkq=rank_occ(f,q-1), d=rkq-rkb;
    if(d==0) return base+ov;
    uint64_t pos=base+ov, ns=f->num_slots, need=d;
    const uint64_t *run=run_bits_const(f);
    while(need>0){pos++;if(pos>=ns)pos=0;uint64_t bi=pos%64,w=run[pos/64]>>bi;if(w){pos+=__builtin_ctzll(w);need--;}else pos=(pos/64+1)*64-1;}
    return pos;
}

static inline bool slot_is_free(const memento_filter_t *f, uint64_t pos) { return !test_bit(phys_occ_bits_const(f),pos); }
static inline void track_phys_occ(memento_filter_t *f, uint64_t pos) { phys_occ_bits(f)[pos/64]|=(1ULL<<(pos%64)); }
static inline void move_phys_occ(memento_filter_t *f, uint64_t src, uint64_t dst) {
    uint64_t *p=phys_occ_bits(f);
    if(p[src/64]&(1ULL<<(src%64))){p[dst/64]|=(1ULL<<(dst%64));p[src/64]&=~(1ULL<<(src%64));}
}

static void update_offsets_from(memento_filter_t *f, uint64_t first_block) {
    const uint64_t *occ=occ_bits_const(f), *run=run_bits_const(f);
    uint8_t *off=off_array(f);
    uint64_t *op=occ_prefix(f), *rp=run_prefix(f), nb=f->num_blocks;
    if(first_block==0){op[0]=0;rp[0]=0;}
    for(uint64_t b=first_block;b<nb;b++){op[b+1]=op[b]+__builtin_popcountll(occ[b]);rp[b+1]=rp[b]+__builtin_popcountll(run[b]);}
    for(uint64_t b=first_block;b<nb;b++){uint64_t bs=b*64,o=0;if(op[b+1]>op[b]){uint64_t e=select_run(f,op[b]+1);if(e>bs)o=e-bs;}off[b]=(uint8_t)(o>254?255:o);}
}
static uint64_t run_start(const memento_filter_t *f, uint64_t k) { if(k==1)return 0; return (select_run(f,k-1)+1)%f->num_slots; }

static bool find_run(const memento_filter_t *f, uint64_t q,
                     uint64_t *start, uint64_t *end)
{
    /* A run ending at physical slot q can belong to an earlier quotient. */
    if (!test_bit(occ_bits_const(f), q)) return false;
    *end = rank_select(f, q);
    *start = run_start(f, rank_occ(f, q));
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
    uint64_t ns=1; while(ns<cap)ns<<=1;
    uint64_t nb=(ns+63)/64; ns=nb*64;
    uint8_t sb=(uint8_t)(fpb+mb); uint64_t tsb=ns*sb, sw=(tsb+63)/64;
    uint64_t raw=nb*(5*sizeof(uint64_t)+sizeof(uint8_t))+2*sizeof(uint64_t);
    uint64_t ms=(raw+7)&~7ULL, tb=sw*sizeof(uint64_t);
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
static memento_filter_err_t do_insert_at(memento_filter_t *f, uint64_t ins_pos, uint64_t slot_val) {
    if(f->count>=f->num_slots)return MEMENTO_FILTER_ERR_FULL;
    uint64_t *run=run_bits(f),*tbl=slot_table(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask,ns=f->num_slots;
    uint64_t n=ins_pos;{uint64_t scan=ins_pos;while(scan<ns&&!slot_is_free(f,scan))scan++;if(scan>=ns){scan=0;while(scan<ins_pos&&!slot_is_free(f,scan))scan++;if(scan>=ins_pos)return MEMENTO_FILTER_ERR_FULL;}n=scan;}
    if(n>ins_pos){for(uint64_t i=n;i>ins_pos;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}}
    else if(ins_pos>n){if(test_bit(run,ns-1))return MEMENTO_FILTER_ERR_FULL;
        uint64_t lv=slot_get(tbl,ns-1,sb,mask); bool lr=test_bit(run,ns-1);
        for(uint64_t i=ns-1;i>ins_pos;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}
        for(uint64_t i=n;i>0;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}
        slot_set(tbl,0,sb,mask,lv);track_phys_occ(f,0);if(lr)set_bit(run,0);else clear_bit(run,0);}
    slot_set(tbl,ins_pos,sb,mask,slot_val);track_phys_occ(f,ins_pos);f->count++;
    {uint64_t fb=(ins_pos>n)?0:(ins_pos/64);update_offsets_from(f,fb);}return MEMENTO_FILTER_OK;
}
static memento_filter_err_t do_insert_extend(memento_filter_t *f, uint64_t ip, uint64_t sv, uint64_t rend) {
    memento_filter_err_t e=do_insert_at(f,ip,sv);if(e!=MEMENTO_FILTER_OK)return e;
    clear_bit(run_bits(f),rend);set_bit(run_bits(f),ip);
    uint64_t fb=(rend<ip?rend:ip)/64;update_offsets_from(f,fb);return MEMENTO_FILTER_OK;
}
static memento_filter_err_t create_run(memento_filter_t *f, uint64_t q, uint64_t sv) {
    if(f->count>=f->num_slots)return MEMENTO_FILTER_ERR_FULL;
    uint64_t *occ=occ_bits(f),*run=run_bits(f),*tbl=slot_table(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask,ns=f->num_slots;
    if(slot_is_free(f,q)){slot_set(tbl,q,sb,mask,sv);track_phys_occ(f,q);set_bit(occ,q);set_bit(run,q);f->count++;update_offsets_from(f,q/64);return MEMENTO_FILTER_OK;}
    uint64_t rk=rank_occ(f,q),s=(rk>0)?select_run(f,rk):0,ins_pos=(rk>0)?(s+1)%ns:0;
    if(rk>0&&ins_pos==0)return MEMENTO_FILTER_ERR_FULL;
    uint64_t ce=q,st=0;{while(st<ns){uint64_t nx=(ce+1)%ns;if(slot_is_free(f,nx))break;ce=nx;st++;}if(st>=ns)return MEMENTO_FILTER_ERR_FULL;}
    uint64_t ss=(ce+1)%ns,n=ss;{uint64_t pos=ss;while(pos<ns&&!slot_is_free(f,pos))pos++;if(pos>=ns){pos=0;while(pos<ss&&!slot_is_free(f,pos))pos++;if(pos>=ss)return MEMENTO_FILTER_ERR_FULL;}n=pos;}
    {uint64_t np=n; if(np>ins_pos){for(uint64_t i=np;i>ins_pos;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}}
    else if(ins_pos>np){if(test_bit(run,ns-1))return MEMENTO_FILTER_ERR_FULL;
        uint64_t lv=slot_get(tbl,ns-1,sb,mask);bool lr=test_bit(run,ns-1);
        for(uint64_t i=ns-1;i>ins_pos;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}
        for(uint64_t i=np;i>0;i--){uint64_t dst=i%ns,src=(i-1)%ns,v=slot_get(tbl,src,sb,mask);slot_set(tbl,dst,sb,mask,v);move_phys_occ(f,src,dst);if(test_bit(run,src)){set_bit(run,dst);clear_bit(run,src);}clear_bit(phys_occ_bits(f),src);slot_set(tbl,src,sb,mask,0);}
        slot_set(tbl,0,sb,mask,lv);track_phys_occ(f,0);if(lr)set_bit(run,0);else clear_bit(run,0);}}
    slot_set(tbl,ins_pos,sb,mask,sv);track_phys_occ(f,ins_pos);set_bit(occ,q);set_bit(run,ins_pos);f->count++;
    uint64_t fb=(ins_pos>n)?0:((q<ins_pos?q:ins_pos)/64);update_offsets_from(f,fb);return MEMENTO_FILTER_OK;
}

memento_filter_err_t memento_filter_insert(memento_filter_t *f, uint64_t key) {
    if(!f)return MEMENTO_FILTER_ERR_INVALID_PARAM;
    if(f->count>=f->num_slots)return MEMENTO_FILTER_ERR_FULL;
    uint64_t pfx,mem; key_to_parts(key,f->memento_bits,&pfx,&mem);
    uint64_t q,fp; hash_prefix(pfx,f->quotient_bits,f->fp_bits,f->num_slots,&q,&fp);
    uint64_t rs,re; if(!find_run(f,q,&rs,&re))return create_run(f,q,encode_slot(f,fp,mem));
    uint64_t *tbl_w=slot_table(f); uint8_t sb=slot_bits(f); uint64_t mask=f->slot_mask,ns=f->num_slots;
    uint64_t sl=(re>=rs)?re-rs+1:ns-rs+re+1,pos=rs;
    for(uint64_t step=0;step<sl;){
        if(!test_bit(phys_occ_bits_const(f),pos)){
            uint64_t __sv=slot_get(tbl_w,pos,sb,mask);
            if(slot_fp(f,__sv)==0){pos=(pos+1)%ns;step++;continue;}
        }
        keepsake_box_t box; uint64_t nxt;
        if(!scan_box(f,pos,&box,&nxt)){pos=(pos+1)%ns;step++;continue;}
        if(box.fp==fp){
            if(box.mem_count<=2){uint64_t s=box.first_slot;for(uint64_t i=0;i<box.num_slots;i++){uint64_t sv=slot_get(tbl_w,s,sb,mask);if((slot_fp(f,sv)==fp||slot_fp(f,sv)==0)&&slot_mem(f,sv)==mem)return MEMENTO_FILTER_OK;s=(s+1)%ns;}}
            else{uint64_t lo=0,hi=box.mem_count;while(lo<hi){uint64_t mid=lo+(hi-lo)/2;uint64_t mv=memento_at(f,&box,mid);if(mv==mem)return MEMENTO_FILTER_OK;if(mv<mem)lo=mid+1;else hi=mid;}}
            if(box.num_slots==1){
                uint64_t om=slot_mem(f,slot_get(tbl_w,pos,sb,mask));
                if(mem<om){slot_set(tbl_w,pos,sb,mask,encode_slot(f,fp,mem));uint64_t ip=(pos+1)%ns;memento_filter_err_t e=(pos==re)?do_insert_extend(f,ip,encode_slot(f,fp,om),re):do_insert_at(f,ip,encode_slot(f,fp,om));return e;}
                uint64_t ip=(pos+1)%ns; return (pos==re)?do_insert_extend(f,ip,encode_slot(f,fp,mem),re):do_insert_at(f,ip,encode_slot(f,fp,mem));
            }
            if(box.num_slots==2&&box.mem_count==2){
                uint64_t m0=slot_mem(f,slot_get(tbl_w,pos,sb,mask)),m1=slot_mem(f,slot_get(tbl_w,(pos+1)%ns,sb,mask));
                uint64_t mn=m0;if(m1<mn)mn=m1;if(mem<mn)mn=mem;uint64_t mx=m0;if(m1>mx)mx=m1;if(mem>mx)mx=mem;uint64_t mm=m0+m1+mem-mn-mx;
                slot_set(tbl_w,pos,sb,mask,encode_slot(f,fp,mn));slot_set(tbl_w,(pos+1)%ns,sb,mask,encode_slot(f,0,mx));
                uint64_t ip=(pos+2)%ns; memento_filter_err_t e=(((pos+1)%ns)==re)?do_insert_extend(f,ip,encode_slot(f,0,mm),re):do_insert_at(f,ip,encode_slot(f,0,mm));
                if(e!=MEMENTO_FILTER_OK)return e;
                e=do_insert_at(f,(pos+2)%ns,encode_slot(f,0,1)); if(e==MEMENTO_FILTER_OK)f->count--; return e;
            }
            {uint64_t lo=0,hi=box.mem_count;while(lo<hi){uint64_t mid=lo+(hi-lo)/2;if(memento_at(f,&box,mid)<=mem)lo=mid+1;else hi=mid;}
            uint64_t ip,enc; bool ext=false; memento_filter_err_t e;
            if(lo==0){slot_set(tbl_w,pos,sb,mask,encode_slot(f,fp,mem));ip=(pos+2+box.len_slots)%ns;enc=encode_slot(f,0,box.m_min);}
            else if(lo==box.mem_count){slot_set(tbl_w,(pos+1)%ns,sb,mask,encode_slot(f,0,mem));uint64_t on=box.mem_count-2;ip=(pos+2+box.len_slots+on)%ns;enc=encode_slot(f,0,box.m_max);ext=((pos+box.num_slots-1)%ns)==re;}
            else{ip=(pos+2+box.len_slots+lo-1)%ns;enc=encode_slot(f,0,mem);}
            if(ext)e=do_insert_extend(f,ip,enc,re);else e=do_insert_at(f,ip,enc); if(e!=MEMENTO_FILTER_OK)return e;
            uint64_t len_base=(pos+2)%ns,lsv=slot_get(tbl_w,len_base,sb,mask),on=slot_mem(f,lsv);
            uint64_t nn=on+1, nls=len_slots_for(nn,f->memento_bits);
            if(nls>box.len_slots){for(uint64_t i=box.len_slots;i<nls;i++){uint64_t ins=(len_base+i)%ns;e=do_insert_at(f,ins,encode_slot(f,0,0));if(e!=MEMENTO_FILTER_OK)return e;}}
            encode_length(f,tbl_w,len_base,nn); return MEMENTO_FILTER_OK;}
        }
        if(box.fp>fp){memento_filter_err_t e=do_insert_at(f,pos,encode_slot(f,fp,mem));return e;}
        step+=box.num_slots;pos=nxt;
    }
    return do_insert_extend(f,(re+1)%ns,encode_slot(f,fp,mem),re);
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
    for (uint64_t i = 1; i + 1 < count; ++i) {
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
    uint64_t first_block = run_begin > run_end ? 0 :
        (quotient < run_begin ? quotient : run_begin) / 64;
    update_offsets_from(f, first_block);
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
