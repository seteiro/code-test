#include "contract.h"
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdio.h>

#define GA_MAX_THREADS 10

typedef struct { int32_t to; uint32_t w; uint32_t tbit; } AdjE;   /* 12 bytes */
typedef struct { int32_t to; uint32_t w; }              Adj8;   /* 8 bytes */
typedef struct { uint64_t d; int32_t v; }               HItem;  /* 16 bytes */
typedef struct { HItem *a; int32_t n; int32_t cap; }    Heap;
typedef struct { uint64_t d; int32_t v; int32_t next; } DItem;  /* 16 bytes */

static void *xmalloc(size_t sz){ void*p=malloc(sz?sz:1); if(!p) abort(); return p; }
static void *xcalloc(size_t n,size_t sz){ void*p=calloc(n?n:1,sz?sz:1); if(!p) abort(); return p; }

/* ---------------- 4-ary heap ---------------- */
static void heap_init(Heap*h,int32_t cap){ h->a=(HItem*)xmalloc((size_t)cap*sizeof(HItem)); h->n=0; h->cap=cap; }
static void heap_free(Heap*h){ free(h->a); h->a=NULL; h->n=0; h->cap=0; }
static void heap_ensure(Heap*h,int32_t cap){
    if(cap<=h->cap) return;
    int32_t nc=h->cap?h->cap:4096; while(nc<cap) nc*=2;
    HItem*na=(HItem*)realloc(h->a,(size_t)nc*sizeof(HItem)); if(!na) abort();
    h->a=na; h->cap=nc;
}
static inline void heap_push(Heap*h,uint64_t d,int32_t v){
    if(h->n==h->cap) heap_ensure(h,h->n+1);
    HItem*a=h->a; int32_t i=h->n++;
    while(i>0){ int32_t p=(i-1)>>2; if(a[p].d<=d) break; a[i]=a[p]; i=p; }
    a[i].d=d; a[i].v=v;
}
static inline HItem heap_pop(Heap*h){
    HItem*a=h->a; HItem top=a[0]; HItem last=a[--h->n];
    int32_t i=0,n=h->n;
    for(;;){
        int32_t c=4*i+1; if(c>=n) break;
        int32_t e=c+4; if(e>n) e=n;
        int32_t b=c;
        for(int32_t k=c+1;k<e;++k) if(a[k].d<a[b].d) b=k;
        if(a[b].d>=last.d) break;
        a[i]=a[b]; i=b;
    }
    a[i]=last; return top;
}

/* ---------------- Dial circular buckets ---------------- */
typedef struct {
    DItem  *pool; int32_t poolcap; int32_t np;
    int32_t *head; int32_t nb, nmask;
} Dial;
static void dial_alloc(Dial*dl,int32_t nb){
    int32_t want=1; while(want<nb) want<<=1;
    free(dl->head); free(dl->pool);
    dl->head=(int32_t*)xmalloc((size_t)want*sizeof(int32_t));
    dl->nb=want; dl->nmask=want-1;
    dl->poolcap=4096; dl->pool=(DItem*)xmalloc((size_t)dl->poolcap*sizeof(DItem));
    dl->np=0;
}
static void dial_free(Dial*dl){ free(dl->head); free(dl->pool); dl->head=NULL; dl->pool=NULL; }
static inline void dial_reset(Dial*dl){
    memset(dl->head,-1,(size_t)dl->nb*sizeof(int32_t));
    dl->np=0;
}
static inline void dial_push(Dial*dl,uint64_t d,int32_t v){
    int32_t idx=dl->np++;
    if(idx==dl->poolcap){
        int32_t nc=dl->poolcap*2;
        DItem*na=(DItem*)realloc(dl->pool,(size_t)nc*sizeof(DItem)); if(!na) abort();
        dl->pool=na; dl->poolcap=nc;
    }
    int32_t b=(int32_t)(d&(uint64_t)dl->nmask);
    DItem*it=&dl->pool[idx];
    it->d=d; it->v=v; it->next=dl->head[b]; dl->head[b]=idx;
}

/* ---------------- shared task description ---------------- */
typedef struct {
    int32_t n;
    const AdjE *fadj,*radj;
    const int32_t *foff_s,*roff_s;
    const int32_t *moff,*mroff;   /* [K][n+1] */
    const Adj8 *madj,*mradj;      /* [K][mstride] */
    int32_t mstride;
    int32_t K;
    const uint32_t *mmaxw;        /* [K] */
    const int32_t *comp;          /* [K*n] or NULL */
    int32_t nuq;
    const int32_t *uq_src,*uq_dst; const uint32_t *uq_mask; const int32_t *uq_kmask;
    uint64_t *uq_res;
    const int32_t *ooff,*oto,*ow;
    int32_t nchunks;
    const int32_t *clo,*chi;
    int32_t next_q, next_chunk;
    uint64_t tri_cnt[GA_MAX_THREADS], tri_wsum[GA_MAX_THREADS];
} Shared;
typedef struct { Shared *sh; int32_t tid; } Ctx;

/* ---------------- triangle kernel: uint32 wmap (weight doubles as mark) ---------------- */
static void tri_chunk(int32_t lo,int32_t hi,const Shared*sh,uint32_t*wmap,
                      uint64_t*cnt,uint64_t*wsum)
{
    const int32_t *ooff=sh->ooff,*oto=sh->oto,*ow=sh->ow;
    uint64_t c=0,s=0;
    for(int32_t x=lo;x<hi;++x){
        int32_t a=ooff[x], b=ooff[x+1];
        if(a==b) continue;
        for(int32_t i=a;i<b;++i) wmap[oto[i]]=(uint32_t)ow[i];
        for(int32_t i=a;i<b;++i){
            int32_t v=oto[i]; uint64_t wv=(uint64_t)(uint32_t)ow[i];
            for(int32_t j=ooff[v],q=ooff[v+1];j<q;++j){
                int32_t w=oto[j]; uint32_t wx=wmap[w];
                if(wx) { ++c; s += wv + (uint64_t)(uint32_t)ow[j] + (uint64_t)wx; }
            }
        }
        for(int32_t i=a;i<b;++i) wmap[oto[i]]=0;
    }
    *cnt+=c; *wsum+=s;
}

/* ---------------- per-worker state ---------------- */
typedef struct {
    uint64_t *fd,*bd;
    uint32_t *fw; int32_t fwcap;
    uint32_t *bw; int32_t bwcap;
    Dial fdial,bdial;
    Heap fh,bh;
    uint64_t *sdist; uint32_t *stamp; uint32_t cur_stamp;
    int32_t *sorder; int32_t sordcap;
    int32_t *sq; int32_t sqcap;
} Work;

static void grow_u32(uint32_t **p,int32_t *cap){
    int32_t nc=*cap?*cap*2:4096;
    uint32_t *np=(uint32_t*)realloc(*p,(size_t)nc*sizeof(uint32_t)); if(!np) abort();
    *p=np; *cap=nc;
}
static void grow_i32(int32_t **p,int32_t *cap){
    int32_t nc=*cap?*cap*2:4096;
    int32_t *np=(int32_t*)realloc(*p,(size_t)nc*sizeof(int32_t)); if(!np) abort();
    *p=np; *cap=nc;
}

/* ---- bidirectional, shared CSR with per-edge mask test (heap) ---- */
static uint64_t bidir_heap(const Shared*sh,int32_t qi,Work*w)
{
    const int32_t src=sh->uq_src[qi], dst=sh->uq_dst[qi];
    const uint32_t mask=sh->uq_mask[qi];
    const int32_t *foff=sh->foff_s,*roff=sh->roff_s;
    const AdjE *fadj=sh->fadj,*radj=sh->radj;
    uint64_t *fd=w->fd,*bd=w->bd;
    int32_t nf=0,nb=0;
    Heap *fh=&w->fh,*bh=&w->bh;
    uint64_t best=UINT64_MAX;

    fd[src]=0; if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); w->fw[nf++]=(uint32_t)src;
    bd[dst]=0; if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); w->bw[nb++]=(uint32_t)dst;
    fh->n=0; bh->n=0;
    heap_push(fh,0,src); heap_push(bh,0,dst);

    for(;;){
        while(fh->n && fh->a[0].d > fd[fh->a[0].v]) heap_pop(fh);
        while(bh->n && bh->a[0].d > bd[bh->a[0].v]) heap_pop(bh);
        if(!fh->n || !bh->n) break;
        uint64_t fmin=fh->a[0].d, bmin=bh->a[0].d;
        if(fmin+bmin>=best) break;
        if(fmin<=bmin){
            HItem it=heap_pop(fh); int32_t v=it.v; uint64_t d=it.d;
            if(d!=fd[v]) continue;
            if(bd[v]!=UINT64_MAX){ uint64_t c=d+bd[v]; if(c<best) best=c; }
            for(int32_t e=foff[v];e<foff[v+1];++e){
                const AdjE*a=&fadj[e];
                if(a->tbit & mask) continue;
                uint64_t nd=d+(uint64_t)a->w; int32_t x=a->to;
                if(nd<fd[x]){
                    if(fd[x]==UINT64_MAX){ if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); w->fw[nf++]=(uint32_t)x; }
                    fd[x]=nd; heap_push(fh,nd,x);
                }
            }
        } else {
            HItem it=heap_pop(bh); int32_t v=it.v; uint64_t d=it.d;
            if(d!=bd[v]) continue;
            if(fd[v]!=UINT64_MAX){ uint64_t c=d+fd[v]; if(c<best) best=c; }
            for(int32_t e=roff[v];e<roff[v+1];++e){
                const AdjE*a=&radj[e];
                if(a->tbit & mask) continue;
                uint64_t nd=d+(uint64_t)a->w; int32_t x=a->to;
                if(nd<bd[x]){
                    if(bd[x]==UINT64_MAX){ if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); w->bw[nb++]=(uint32_t)x; }
                    bd[x]=nd; heap_push(bh,nd,x);
                }
            }
        }
    }
    for(int32_t i=0;i<nf;++i) fd[w->fw[i]]=UINT64_MAX;
    for(int32_t i=0;i<nb;++i) bd[w->bw[i]]=UINT64_MAX;
    return best;
}

/* ---- bidirectional on filtered CSR, Dial when maxw small else 4-ary heap ---- */
static uint64_t bidir_filt(const Shared*sh,int32_t qi,int32_t k,Work*w)
{
    const int32_t src=sh->uq_src[qi], dst=sh->uq_dst[qi];
    const int32_t *foff=sh->moff + (size_t)k*(sh->n+1);
    const int32_t *roff=sh->mroff + (size_t)k*(sh->n+1);
    const Adj8 *fadj=sh->madj + (size_t)k*(size_t)(sh->mstride);
    const Adj8 *radj=sh->mradj + (size_t)k*(size_t)(sh->mstride);
    uint32_t maxw=sh->mmaxw[k];
    uint64_t *fd=w->fd,*bd=w->bd;
    uint32_t *fw=w->fw,*bw=w->bw; int32_t nf=0,nb=0;
    uint64_t best=UINT64_MAX;

    if(maxw<=4096u){
        int32_t need=(int32_t)maxw+1;
        if(w->fdial.nb<need||!w->fdial.head){ dial_alloc(&w->fdial,need); dial_alloc(&w->bdial,need); }
        Dial *df=&w->fdial,*db=&w->bdial;
        dial_reset(df); dial_reset(db);
        fd[src]=0; if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); fw=w->fw; fw[nf++]=(uint32_t)src;
        bd[dst]=0; if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); bw=w->bw; bw[nb++]=(uint32_t)dst;
        dial_push(df,0,src); dial_push(db,0,dst);
        uint64_t fcur=0,bcur=0;      /* min key candidate of each side */
        int32_t fempty=0,bempty=0;   /* consecutive empty buckets scanned */
        for(;;){
            /* advance forward to next non-empty bucket (or exhaustion) */
            int32_t ffin=-1,bfin=-1;
            fempty=0;
            while(df->head[(int32_t)(fcur&(uint64_t)df->nmask)]<0){
                if(++fempty>df->nb){ ffin=-2; break; }
                ++fcur;
            }
            bempty=0;
            while(db->head[(int32_t)(bcur&(uint64_t)db->nmask)]<0){
                if(++bempty>db->nb){ bfin=-2; break; }
                ++bcur;
            }
            int fex = (ffin==-2), bex = (bfin==-2);
            if(fex && bex) break;
            if(fex) fcur=UINT64_MAX;      /* forward exhausted: only backward may run */
            if(bex) bcur=UINT64_MAX;
            if(fcur==UINT64_MAX && bcur==UINT64_MAX) break;
            if(fcur+bcur>=best) break;    /* careful: avoid overflow via both-exhausted check above */
            if(fcur<=bcur){
                int32_t b=(int32_t)(fcur&(uint64_t)df->nmask);
                int32_t idx=df->head[b]; df->head[b]=-1;
                int32_t keep=-1;
                while(idx>=0){
                    DItem it=df->pool[idx]; idx=it.next;
                    if(it.d!=fcur){ /* future key sharing this bucket: defer */
                        df->pool[idx].next=keep; keep=idx;
                        continue;
                    }
                    int32_t v=it.v;
                    if(it.d!=fd[v]) continue;
                    if(bd[v]!=UINT64_MAX){ uint64_t c=it.d+bd[v]; if(c<best) best=c; }
                    for(int32_t e=foff[v];e<foff[v+1];++e){
                        uint64_t nd=it.d+(uint64_t)fadj[e].w; int32_t x=fadj[e].to;
                        if(nd<fd[x]){
                            if(fd[x]==UINT64_MAX){ if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); w->fw[nf++]=(uint32_t)x; }
                            fd[x]=nd; dial_push(df,nd,x);
                        }
                    }
                }
                df->head[b]=keep;
            } else {
                int32_t b=(int32_t)(bcur&(uint64_t)db->nmask);
                int32_t idx=db->head[b]; db->head[b]=-1;
                int32_t keep=-1;
                while(idx>=0){
                    DItem it=db->pool[idx]; idx=it.next;
                    if(it.d!=bcur){
                        db->pool[idx].next=keep; keep=idx;
                        continue;
                    }
                    int32_t v=it.v;
                    if(it.d!=bd[v]) continue;
                    if(fd[v]!=UINT64_MAX){ uint64_t c=it.d+fd[v]; if(c<best) best=c; }
                    for(int32_t e=roff[v];e<roff[v+1];++e){
                        uint64_t nd=it.d+(uint64_t)radj[e].w; int32_t x=radj[e].to;
                        if(nd<bd[x]){
                            if(bd[x]==UINT64_MAX){ if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); w->bw[nb++]=(uint32_t)x; }
                            bd[x]=nd; dial_push(db,nd,x);
                        }
                    }
                }
                db->head[b]=keep;
            }
        }
    } else {
        Heap *fh=&w->fh,*bh=&w->bh; fh->n=0; bh->n=0;
        fd[src]=0; if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); fw=w->fw; fw[nf++]=(uint32_t)src;
        bd[dst]=0; if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); bw=w->bw; bw[nb++]=(uint32_t)dst;
        heap_push(fh,0,src); heap_push(bh,0,dst);
        for(;;){
            while(fh->n && fh->a[0].d>fd[fh->a[0].v]) heap_pop(fh);
            while(bh->n && bh->a[0].d>bd[bh->a[0].v]) heap_pop(bh);
            if(!fh->n||!bh->n) break;
            uint64_t fmin=fh->a[0].d,bmin=bh->a[0].d;
            if(fmin+bmin>=best) break;
            if(fmin<=bmin){
                HItem it=heap_pop(fh); int32_t v=it.v; uint64_t d=it.d;
                if(d!=fd[v]) continue;
                if(bd[v]!=UINT64_MAX){ uint64_t c=d+bd[v]; if(c<best) best=c; }
                for(int32_t e=foff[v];e<foff[v+1];++e){
                    uint64_t nd=d+(uint64_t)fadj[e].w; int32_t x=fadj[e].to;
                    if(nd<fd[x]){
                        if(fd[x]==UINT64_MAX){ if(nf==w->fwcap) grow_u32(&w->fw,&w->fwcap); w->fw[nf++]=(uint32_t)x; }
                        fd[x]=nd; heap_push(fh,nd,x);
                    }
                }
            } else {
                HItem it=heap_pop(bh); int32_t v=it.v; uint64_t d=it.d;
                if(d!=bd[v]) continue;
                if(fd[v]!=UINT64_MAX){ uint64_t c=d+fd[v]; if(c<best) best=c; }
                for(int32_t e=roff[v];e<roff[v+1];++e){
                    uint64_t nd=d+(uint64_t)radj[e].w; int32_t x=radj[e].to;
                    if(nd<bd[x]){
                        if(bd[x]==UINT64_MAX){ if(nb==w->bwcap) grow_u32(&w->bw,&w->bwcap); w->bw[nb++]=(uint32_t)x; }
                        bd[x]=nd; heap_push(bh,nd,x);
                    }
                }
            }
        }
    }
    for(int32_t i=0;i<nf;++i) fd[w->fw[i]]=UINT64_MAX;
    for(int32_t i=0;i<nb;++i) bd[w->bw[i]]=UINT64_MAX;
    return best;
}

/* ---------- worker ---------- */
static void* worker(void*arg){
    Ctx*c=(Ctx*)arg; Shared*sh=c->sh; int32_t n=sh->n;
    Work w; memset(&w,0,sizeof w);
    w.fd=(uint64_t*)xmalloc((size_t)n*8);
    w.bd=(uint64_t*)xmalloc((size_t)n*8);
    w.fwcap=4096; w.fw=(uint32_t*)xmalloc((size_t)w.fwcap*4);
    w.bwcap=4096; w.bw=(uint32_t*)xmalloc((size_t)w.bwcap*4);
    w.sordcap=4096; w.sorder=(int32_t*)xmalloc((size_t)w.sordcap*4);
    w.sqcap=4096; w.sq=(int32_t*)xmalloc((size_t)w.sqcap*4);
    heap_init(&w.fh,4096); heap_init(&w.bh,4096);
    uint32_t *wmap=(uint32_t*)calloc((size_t)n,sizeof(uint32_t));
    if(!wmap) abort();
    for(int32_t i=0;i<n;++i){ w.fd[i]=UINT64_MAX; w.bd[i]=UINT64_MAX; }

    /* query phase */
    for(;;){
        int32_t i=__atomic_fetch_add(&sh->next_q,1,__ATOMIC_RELAXED);
        if(i>=sh->nuq) break;
        int32_t k=sh->uq_kmask[i];
        if(k==-2) continue;                 /* weak-component pre-answered */
        uint64_t r;
        if(k<0) r=bidir_heap(sh,i,&w);
        else    r=bidir_filt(sh,i,k,&w);
        sh->uq_res[i]=r;
    }
    /* triangle phase */
    uint64_t tc=0,tw=0;
    for(;;){
        int32_t ch=__atomic_fetch_add(&sh->next_chunk,1,__ATOMIC_RELAXED);
        if(ch>=sh->nchunks) break;
        tri_chunk(sh->clo[ch],sh->chi[ch],sh,wmap,&tc,&tw);
    }
    if(getenv("GA_TR")&&(c->tid==0||c->tid==1)) fprintf(stderr,"tid%d tc=%llu n=%d next_chunk=%d\n",c->tid,(unsigned long long)tc,sh->nchunks,sh->next_chunk);
    sh->tri_cnt[c->tid]=tc; sh->tri_wsum[c->tid]=tw;

    free(wmap); free(w.fd); free(w.bd); free(w.fw); free(w.bw);
    free(w.sorder); free(w.sq); free(w.sdist); free(w.stamp);
    heap_free(&w.fh); heap_free(&w.bh);
    dial_free(&w.fdial); dial_free(&w.bdial);
    return NULL;
}

/* ---------- DSU ---------- */
static int32_t dsu_find(int32_t*p,int32_t x){
    while(p[x]!=x){ p[x]=p[p[x]]; x=p[x]; }
    return x;
}
static void dsu_unite(int32_t*p,int32_t a,int32_t b){
    a=dsu_find(p,a); b=dsu_find(p,b);
    if(a==b) return;
    if(p[a]<0||p[b]<0) return;
    p[b]=a;
}

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
        return;
    }
    if (num_edges < 0) num_edges = 0;
    if (num_queries < 0) num_queries = 0;

    const int32_t n = num_nodes, m = num_edges, Q = num_queries;

    /* A. 正向 CSR */
    int32_t *off = (int32_t*)xcalloc((size_t)n+1, sizeof(int32_t));
    for (int32_t e=0;e<m;++e) off[edges[e].u+1]++;
    for (int32_t i=0;i<n;++i)  off[i+1]+=off[i];
    int32_t *pos = (int32_t*)xmalloc((size_t)n*sizeof(int32_t));
    memcpy(pos, off, (size_t)n*sizeof(int32_t));
    AdjE *adj = (AdjE*)xmalloc((size_t)m*sizeof(AdjE));
    for (int32_t e=0;e<m;++e){
        const GraphEdge *g=&edges[e]; int32_t p=pos[g->u]++;
        adj[p].to=g->v; adj[p].w=g->w; adj[p].tbit=1u<<(g->tag&31);
    }
    free(pos);

    /* B. 反向 CSR */
    int32_t *roff = (int32_t*)xcalloc((size_t)n+1, sizeof(int32_t));
    for (int32_t e=0;e<m;++e) roff[edges[e].v+1]++;
    for (int32_t i=0;i<n;++i)  roff[i+1]+=roff[i];
    pos = (int32_t*)xmalloc((size_t)n*sizeof(int32_t));
    memcpy(pos, roff, (size_t)n*sizeof(int32_t));
    AdjE *radj = (AdjE*)xmalloc((size_t)m*sizeof(AdjE));
    for (int32_t e=0;e<m;++e){
        const GraphEdge *g=&edges[e]; int32_t p=pos[g->v]++;
        radj[p].to=g->u; radj[p].w=g->w; radj[p].tbit=1u<<(g->tag&31);
    }
    free(pos);

    /* C. 无向投影 CSR（去重 + min_w） */
    int32_t *rd=(int32_t*)xcalloc((size_t)n+1,sizeof(int32_t));
    size_t act=0;
    for(int32_t e=0;e<m;++e){
        const GraphEdge*g=&edges[e];
        if(g->tag==7 || g->u==g->v) continue;
        int32_t a=g->u<g->v?g->u:g->v, b=g->u<g->v?g->v:g->u;
        rd[a+1]++; rd[b+1]++; act++;
    }
    for(int32_t i=0;i<n;++i) rd[i+1]+=rd[i];

    int32_t *rto=(int32_t*)xmalloc(((size_t)act*2)*sizeof(int32_t));
    int32_t *rw =(int32_t*)xmalloc(((size_t)act*2)*sizeof(int32_t));
    pos=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
    memcpy(pos,rd,(size_t)n*sizeof(int32_t));
    for(int32_t e=0;e<m;++e){
        const GraphEdge*g=&edges[e];
        if(g->tag==7 || g->u==g->v) continue;
        int32_t a=g->u<g->v?g->u:g->v, b=g->u<g->v?g->v:g->u;
        int32_t pa=pos[a]++; rto[pa]=b; rw[pa]=(int32_t)g->w;
        int32_t pb=pos[b]++; rto[pb]=a; rw[pb]=(int32_t)g->w;
    }
    free(pos);

    int32_t *uoff=(int32_t*)xmalloc(((size_t)n+1)*sizeof(int32_t));
    int32_t *uto =(int32_t*)xmalloc(((size_t)act*2? (size_t)act*2:1)*sizeof(int32_t));
    int32_t *uw  =(int32_t*)xmalloc(((size_t)act*2? (size_t)act*2:1)*sizeof(int32_t));
    uint32_t *mk=(uint32_t*)xcalloc((size_t)n,sizeof(uint32_t));
    int32_t cur=0;
    for(int32_t x=0;x<n;++x){
        uoff[x]=cur;
        /* first pass: dedup with min_w, mark 0x80000000|w */
        for(int32_t i=rd[x];i<rd[x+1];++i){
            int32_t y=rto[i]; uint32_t w=(uint32_t)rw[i];
            if(mk[y]){ uint32_t old=mk[y]&0x7FFFFFFFu; if(w<old) mk[y]=0x80000000u|w; }
            else { mk[y]=0x80000000u|w; uto[cur]=y; uw[cur]=1; ++cur; }
        }
        for(int32_t i=uoff[x];i<cur;++i) uw[i]=(int32_t)(mk[uto[i]]&0x7FFFFFFFu);
        for(int32_t i=uoff[x];i<cur;++i) mk[uto[i]]=0;
    }
    uoff[n]=cur;
    free(mk); free(rto); free(rw); free(rd);

    /* D. 按 (deg, id) 定向成 DAG */
    int32_t *deg=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
    for(int32_t x=0;x<n;++x) deg[x]=uoff[x+1]-uoff[x];

    int32_t *ooff=(int32_t*)xcalloc((size_t)n+1,sizeof(int32_t));
    for(int32_t x=0;x<n;++x)
        for(int32_t i=uoff[x];i<uoff[x+1];++i){
            int32_t y=uto[i];
            if(deg[x]<deg[y] || (deg[x]==deg[y] && x<y)) ooff[x+1]++;
        }
    for(int32_t i=0;i<n;++i) ooff[i+1]+=ooff[i];

    int32_t *oto=(int32_t*)xmalloc(((size_t)cur? (size_t)cur:1)*sizeof(int32_t));
    int32_t *ow =(int32_t*)xmalloc(((size_t)cur? (size_t)cur:1)*sizeof(int32_t));
    pos=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
    memcpy(pos,ooff,(size_t)n*sizeof(int32_t));
    for(int32_t x=0;x<n;++x)
        for(int32_t i=uoff[x];i<uoff[x+1];++i){
            int32_t y=uto[i];
            if(deg[x]<deg[y] || (deg[x]==deg[y] && x<y)){
                int32_t p=pos[x]++; oto[p]=y; ow[p]=uw[i];
            }
        }
    free(pos); free(deg); free(uto); free(uw);

    /* E. 查询去重 */
    int32_t  *uq_src =(int32_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(int32_t));
    int32_t  *uq_dst =(int32_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(int32_t));
    uint32_t *uq_mask=(uint32_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(uint32_t));
    uint64_t *uq_res =(uint64_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(uint64_t));
    int32_t  *qmap   =(int32_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(int32_t));
    int32_t  *uq_kmask=(int32_t*)xmalloc(((size_t)Q? (size_t)Q:1)*sizeof(int32_t));
    int32_t nuq=0;
    for(int32_t q=0;q<Q;++q){
        int32_t s=queries[q].src, d=queries[q].dst;
        qmap[q]=-1;
        if(s==d){ out_dist[q]=0; continue; }
        if(s<0||s>=n||d<0||d>=n){ out_dist[q]=UINT64_MAX; continue; }
        uint32_t msk=(uint32_t)queries[q].forbidden_mask;
        int32_t k=-1;
        for(int32_t i=0;i<nuq;++i)
            if(uq_src[i]==s&&uq_dst[i]==d&&uq_mask[i]==msk){ k=i; break; }
        if(k<0){ k=nuq++; uq_src[k]=s; uq_dst[k]=d; uq_mask[k]=msk; }
        qmap[q]=k;
    }

    /* F. 去重后的 mask 集 + 每 mask 过滤 CSR + 弱连通分量 */
    int32_t K=0;
    int32_t *kmask_of_uq=(int32_t*)xmalloc(((size_t)nuq? (size_t)nuq:1)*sizeof(int32_t));
    uint32_t *kmasks=(uint32_t*)xmalloc(((size_t)nuq? (size_t)nuq:1)*sizeof(uint32_t));
    for(int32_t i=0;i<nuq;++i){
        int32_t k=-1;
        for(int32_t j=0;j<K;++j) if(kmasks[j]==uq_mask[i]){ k=j; break; }
        if(k<0){ k=K++; kmasks[k]=uq_mask[i]; }
        kmask_of_uq[i]=k;
    }
    (void)uq_kmask;
    int32_t Kkeep=K;
    /* memory guard for filtered CSR: K*(2*m*8 + 2*(n+1)*4) <= 64MB */
    uint64_t filt_bytes = (uint64_t)Kkeep*(2ull*(uint64_t)m*8ull + 2ull*(uint64_t)(n+1)*4ull);
    int use_filt = (Kkeep>0 && Kkeep<=16 && filt_bytes <= (64ull<<20));

    int32_t *moff=NULL,*mroff=NULL,*comp=NULL;
    Adj8 *madj=NULL,*mradj=NULL;
    uint32_t *mmaxw=(uint32_t*)xcalloc((size_t)(Kkeep?Kkeep:1),sizeof(uint32_t));
    int32_t *usable_k=(int32_t*)xmalloc(((size_t)(Kkeep?Kkeep:1))*sizeof(int32_t));
    for(int32_t k=0;k<Kkeep;++k) usable_k[k]=-1;

    if(use_filt){
        moff=(int32_t*)xcalloc((size_t)Kkeep*(size_t)(n+1),sizeof(int32_t));
        mroff=(int32_t*)xcalloc((size_t)Kkeep*(size_t)(n+1),sizeof(int32_t));
        madj=(Adj8*)xmalloc((size_t)Kkeep*(size_t)(m?m:1)*sizeof(Adj8));
        mradj=(Adj8*)xmalloc((size_t)Kkeep*(size_t)(m?m:1)*sizeof(Adj8));
        for(int32_t k=0;k<Kkeep;++k){
            uint32_t mask=kmasks[k];
            int32_t *fo=moff+(size_t)k*(n+1);
            int32_t *ro=mroff+(size_t)k*(n+1);
            Adj8 *fa=madj+(size_t)k*(size_t)(m?m:1);
            Adj8 *ra=mradj+(size_t)k*(size_t)(m?m:1);
            for(int32_t e=0;e<m;++e){
                const GraphEdge*g=&edges[e];
                if((1u<<(g->tag&31))&mask) continue;
                fo[g->u+1]++; ro[g->v+1]++;
            }
            for(int32_t i=0;i<n;++i){ fo[i+1]+=fo[i]; ro[i+1]+=ro[i]; }
            int32_t *fp=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
            int32_t *rp=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
            memcpy(fp,fo,(size_t)n*sizeof(int32_t));
            memcpy(rp,ro,(size_t)n*sizeof(int32_t));
            uint32_t mw=0;
            for(int32_t e=0;e<m;++e){
                const GraphEdge*g=&edges[e];
                if((1u<<(g->tag&31))&mask) continue;
                int32_t p=fp[g->u]++; fa[p].to=g->v; fa[p].w=g->w;
                int32_t q=rp[g->v]++; ra[q].to=g->u; ra[q].w=g->w;
                if(g->w>mw) mw=g->w;
            }
            mmaxw[k]=mw;
            free(fp); free(rp);
        }
        /* weak components per mask using filtered undirected edges */
        comp=(int32_t*)xmalloc((size_t)Kkeep*(size_t)n*sizeof(int32_t));
        for(int32_t k=0;k<Kkeep;++k){
            int32_t *cc=comp+(size_t)k*n;
            int32_t *parent=(int32_t*)xmalloc((size_t)n*sizeof(int32_t));
            for(int32_t i=0;i<n;++i) parent[i]=i;
            const int32_t *fo=moff+(size_t)k*(n+1);
            const Adj8 *fa=madj+(size_t)k*(size_t)(m?m:1);
            for(int32_t u=0;u<n;++u){
                for(int32_t e=fo[u];e<fo[u+1];++e){
                    int32_t v=fa[e].to;
                    dsu_unite(parent,u,v);
                }
            }
            for(int32_t i=0;i<n;++i) cc[i]=dsu_find(parent,i);
            free(parent);
        }
    }

    /* G. 工作量加权三角形分块 */
    int64_t *csum=(int64_t*)xmalloc((size_t)(n+1)*sizeof(int64_t));
    csum[0]=0;
    for(int32_t x=0;x<n;++x){
        int64_t cc=0;
        for(int32_t i=ooff[x];i<ooff[x+1];++i) cc += ooff[oto[i]+1]-ooff[oto[i]];
        csum[x+1]=csum[x]+cc;
    }
    int64_t total=csum[n];
    int32_t *clo=(int32_t*)xmalloc(((size_t)n+1)*sizeof(int32_t));
    int32_t *chi=(int32_t*)xmalloc(((size_t)n+1)*sizeof(int32_t));
    int32_t nchunks=0;
    if(total<=0){
        if(n>0){ clo[0]=0; chi[0]=n; nchunks=1; }
    } else {
        int32_t target=GA_MAX_THREADS*4;
        if(target>n) target=n;
        if(target<1) target=1;
        int32_t prev=0;
        for(int32_t ch=0; ch<target; ++ch){
            int64_t goal=(total*(int64_t)(ch+1))/target;
            int32_t lo=prev, hi=n-1;
            while(lo<hi){ int32_t mid=(lo+hi)>>1; if(csum[mid+1]>=goal) hi=mid; else lo=mid+1; }
            int32_t end=lo+1;
            if(end>n) end=n;
            if(prev<end){ clo[nchunks]=prev; chi[nchunks]=end; ++nchunks; prev=end; }
        }
        if(prev<n){ clo[nchunks]=prev; chi[nchunks]=n; ++nchunks; }
    }
    free(csum);
    if(getenv("GA_CHK")){ int32_t pv=0; for(int32_t i=0;i<nchunks;i++){ if(clo[i]!=pv){ fprintf(stderr,"GAP/OVERLAP chunk %d: clo=%d pv=%d\n",i,clo[i],pv); break;} pv=chi[i]; } if(pv!=n) fprintf(stderr,"END pv=%d n=%d\n",pv,n); fprintf(stderr,"nchunks=%d\n",nchunks); }

    /* H. 并行区 */
    if(use_filt){
        for(int32_t i=0;i<nuq;++i){
            int32_t k=kmask_of_uq[i];
            int32_t s=uq_src[i], d=uq_dst[i];
            if(comp && comp[(size_t)k*n+s] != comp[(size_t)k*n+d]){
                uq_res[i]=UINT64_MAX;
                uq_kmask[i]=-2;        /* pre-answered */
                continue;
            }
            uq_kmask[i]=k;
        }
    } else {
        for(int32_t i=0;i<nuq;++i) uq_kmask[i]=-1;
    }

    Shared sh; memset(&sh,0,sizeof sh);
    sh.n=n; sh.foff_s=off; sh.fadj=adj; sh.roff_s=roff; sh.radj=radj;
    sh.moff=moff; sh.mroff=mroff; sh.madj=madj; sh.mradj=mradj; sh.mstride=(m?m:1); sh.K=Kkeep;
    sh.mmaxw=mmaxw; sh.comp=comp;
    sh.nuq=nuq; sh.uq_src=uq_src; sh.uq_dst=uq_dst; sh.uq_mask=uq_mask; sh.uq_kmask=uq_kmask; sh.uq_res=uq_res;
    sh.ooff=ooff; sh.oto=oto; sh.ow=ow;
    sh.nchunks=nchunks; sh.clo=clo; sh.chi=chi;

    int T=1;
    if(m>=4096 || n>=4096) T=GA_MAX_THREADS;
    if(getenv("GA_1T")) T=1; if(getenv("GA_T2")) T=2;

    Ctx ctx[GA_MAX_THREADS]; pthread_t th[GA_MAX_THREADS]; int ok[GA_MAX_THREADS]={0};
    for(int i=0;i<T;++i){ ctx[i].sh=&sh; ctx[i].tid=i; }
    for(int i=1;i<T;++i)
        if(pthread_create(&th[i],NULL,worker,&ctx[i])==0) ok[i]=1;
        else worker(&ctx[i]);
    worker(&ctx[0]);
    for(int i=1;i<T;++i) if(ok[i]) pthread_join(th[i],NULL);

    uint64_t tc=0,tw=0;
    if(getenv("GA_TR")) for(int i=0;i<T;++i) fprintf(stderr,"  w%d tc=%llu\n",i,(unsigned long long)sh.tri_cnt[i]);
    for(int i=0;i<T;++i){ tc+=sh.tri_cnt[i]; tw+=sh.tri_wsum[i]; }
    if(getenv("GA_TR")) fprintf(stderr,"SUM tc=%llu T=%d nchunks=%d\n",(unsigned long long)tc,T,nchunks);
    out_result->triangle_count=tc; out_result->triangle_weight_sum=tw;
    for(int32_t q=0;q<Q;++q) if(qmap[q]>=0) out_dist[q]=uq_res[qmap[q]];

    free(off); free(adj); free(roff); free(radj);
    free(uoff); free(ooff); free(oto); free(ow);
    free(clo); free(chi);
    free(moff); free(mroff); free(madj); free(mradj); free(comp); free(mmaxw);
    free(usable_k); free(kmasks); free(kmask_of_uq);
    free(uq_src); free(uq_dst); free(uq_mask); free(uq_res); free(qmap);
    free(uq_kmask);
}
