/*
 * L1 + L2 cache hierarchy simulator with stream-buffer prefetching.
 *
 *   ./sim <BLOCKSIZE> <L1_SIZE> <L1_ASSOC> <L2_SIZE> <L2_ASSOC> <PREF_N> <PREF_M> <trace_file>
 *
 * - Generic CACHE module that can be stacked into any number of levels.
 * - LRU replacement, write-back + write-allocate (WBWA).
 * - Optional prefetch unit on the last-level cache: N stream buffers of M blocks,
 *   all entries searched, LRU among buffers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "sim.h"

typedef struct {
   int      valid;
   int      dirty;
   uint32_t tag;
   uint32_t lru;            /* 0 = most recently used */
} block_t;

typedef struct {
   int       valid;
   uint32_t *blocks;        /* M consecutive block addresses, head first */
   uint32_t  lru;           /* 0 = most recently used buffer */
} stream_buf_t;

typedef struct cache {
   const char   *name;
   uint32_t      sets, assoc, index_bits, offset_bits;
   block_t      *blk;       /* sets * assoc */
   struct cache *next;      /* NULL = main memory */

   /* prefetch unit */
   uint32_t      pref_n, pref_m;
   stream_buf_t *sb;

   /* statistics */
   uint64_t reads, read_misses, writes, write_misses, writebacks, prefetches;
   uint64_t pf_reads, pf_read_misses;      /* reads that came from an upper-level prefetch */
} cache_t;

static uint64_t memory_traffic = 0;

static uint32_t log2u(uint32_t x) { uint32_t n = 0; while (x > 1) { x >>= 1; n++; } return n; }

static cache_t *cache_new(const char *name, uint32_t size, uint32_t assoc, uint32_t blocksize,
                          uint32_t pref_n, uint32_t pref_m) {
   cache_t *c = calloc(1, sizeof(cache_t));
   c->name = name;
   c->assoc = assoc;
   c->sets = size / (assoc * blocksize);
   c->index_bits = log2u(c->sets);
   c->offset_bits = log2u(blocksize);
   c->blk = calloc((size_t)c->sets * assoc, sizeof(block_t));
   for (uint32_t s = 0; s < c->sets; s++)
      for (uint32_t w = 0; w < assoc; w++) c->blk[s * assoc + w].lru = w;
   c->pref_n = pref_n;
   c->pref_m = pref_m;
   if (pref_n) {
      c->sb = calloc(pref_n, sizeof(stream_buf_t));
      for (uint32_t i = 0; i < pref_n; i++) {
         c->sb[i].blocks = calloc(pref_m, sizeof(uint32_t));
         c->sb[i].lru = i;
      }
   }
   return c;
}

/* make `way` the MRU block of its set */
static void touch_block(block_t *set, uint32_t assoc, uint32_t way) {
   uint32_t old = set[way].lru;
   for (uint32_t w = 0; w < assoc; w++)
      if (set[w].lru < old) set[w].lru++;
   set[way].lru = 0;
}

static void touch_sb(cache_t *c, uint32_t i) {
   uint32_t old = c->sb[i].lru;
   for (uint32_t k = 0; k < c->pref_n; k++)
      if (c->sb[k].lru < old) c->sb[k].lru++;
   c->sb[i].lru = 0;
}

/* returns index of MRU stream buffer holding `blk` (its position in *pos), or -1 */
static int sb_lookup(cache_t *c, uint32_t blk, uint32_t *pos) {
   int best = -1;
   for (uint32_t i = 0; i < c->pref_n; i++) {
      if (!c->sb[i].valid) continue;
      for (uint32_t k = 0; k < c->pref_m; k++) {
         if (c->sb[i].blocks[k] == blk) {
            if (best < 0 || c->sb[i].lru < c->sb[best].lru) { best = (int)i; *pos = k; }
            break;
         }
      }
   }
   return best;
}

static void request(cache_t *c, uint32_t blk, int is_write, int is_prefetch);

/* send a request for block `blk` to the level below `c` */
static void send_down(cache_t *c, uint32_t blk, int is_write, int is_prefetch) {
   if (c->next) request(c->next, blk, is_write, is_prefetch);
   else memory_traffic++;
}

/* fill stream buffer i with blocks first .. first+M-1; prefetch the last `count` of them */
static void sb_fill(cache_t *c, uint32_t i, uint32_t first, uint32_t count) {
   for (uint32_t k = 0; k < c->pref_m; k++) c->sb[i].blocks[k] = first + k;
   c->sb[i].valid = 1;
   for (uint32_t k = c->pref_m - count; k < c->pref_m; k++) {
      c->prefetches++;
      send_down(c, first + k, 0, 1);
   }
   touch_sb(c, i);
}

static void request(cache_t *c, uint32_t blk, int is_write, int is_prefetch) {
   uint32_t index = blk & (c->sets - 1);
   uint32_t tag = blk >> c->index_bits;
   block_t *set = &c->blk[index * c->assoc];

   if (is_write) c->writes++;
   else if (is_prefetch) c->pf_reads++;
   else c->reads++;

   int way = -1;
   for (uint32_t w = 0; w < c->assoc; w++)
      if (set[w].valid && set[w].tag == tag) { way = (int)w; break; }
   int cache_hit = (way >= 0);

   uint32_t pos = 0;
   int sb = c->pref_n ? sb_lookup(c, blk, &pos) : -1;

   if (!cache_hit) {
      if (sb < 0) {                                   /* miss in cache and stream buffers */
         if (is_write) c->write_misses++;
         else if (is_prefetch) c->pf_read_misses++;
         else c->read_misses++;
      }
      /* step 1: make space (evict the LRU block, writing it back if dirty) */
      for (uint32_t w = 0; w < c->assoc; w++) if (!set[w].valid) { way = (int)w; break; }
      if (way < 0) {
         for (uint32_t w = 0; w < c->assoc; w++) if (set[w].lru == c->assoc - 1) { way = (int)w; break; }
         if (set[way].dirty) {
            c->writebacks++;
            send_down(c, (set[way].tag << c->index_bits) | index, 1, 0);
         }
      }
      /* step 2: bring the block in - from the stream buffer if it has it, else from below */
      if (sb < 0) send_down(c, blk, 0, 0);
      set[way].valid = 1;
      set[way].dirty = 0;
      set[way].tag = tag;
   }
   touch_block(set, c->assoc, (uint32_t)way);
   if (is_write) set[way].dirty = 1;

   if (c->pref_n) {
      if (sb >= 0) {
         /* scenarios 2 & 4: drop entries up to X, refill so the buffer holds X+1 .. X+M */
         sb_fill(c, (uint32_t)sb, blk + 1, pos + 1);
      } else if (!cache_hit) {
         /* scenario 1: start a new stream in the least-recently-used buffer */
         uint32_t lru = 0;
         for (uint32_t i = 0; i < c->pref_n; i++) if (c->sb[i].lru == c->pref_n - 1) lru = i;
         sb_fill(c, lru, blk + 1, c->pref_m);
      }
      /* scenario 3 (cache hit, buffer miss): nothing to do */
   }
}

static void print_contents(cache_t *c) {
   printf("===== %s contents =====\n", c->name);
   for (uint32_t s = 0; s < c->sets; s++) {
      block_t *set = &c->blk[s * c->assoc];
      int any = 0;
      for (uint32_t w = 0; w < c->assoc; w++) any |= set[w].valid;
      if (!any) continue;
      printf("set %6u: ", s);
      for (uint32_t r = 0; r < c->assoc; r++)          /* MRU -> LRU */
         for (uint32_t w = 0; w < c->assoc; w++)
            if (set[w].valid && set[w].lru == r) printf(" %7x %c", set[w].tag, set[w].dirty ? 'D' : ' ');
      printf("\n");
   }
   if (c->pref_n) {
      printf("\n===== Stream Buffer(s) contents =====\n");
      for (uint32_t r = 0; r < c->pref_n; r++)
         for (uint32_t i = 0; i < c->pref_n; i++)
            if (c->sb[i].valid && c->sb[i].lru == r) {
               for (uint32_t k = 0; k < c->pref_m; k++) printf(" %7x ", c->sb[i].blocks[k]);
               printf("\n");
            }
   }
}

int main(int argc, char *argv[]) {
   if (argc != 9) {
      printf("Usage: %s <BLOCKSIZE> <L1_SIZE> <L1_ASSOC> <L2_SIZE> <L2_ASSOC> <PREF_N> <PREF_M> <trace_file>\n", argv[0]);
      return 1;
   }
   cache_params_t p;
   p.BLOCKSIZE = strtoul(argv[1], NULL, 0);
   p.L1_SIZE   = strtoul(argv[2], NULL, 0);
   p.L1_ASSOC  = strtoul(argv[3], NULL, 0);
   p.L2_SIZE   = strtoul(argv[4], NULL, 0);
   p.L2_ASSOC  = strtoul(argv[5], NULL, 0);
   p.PREF_N    = strtoul(argv[6], NULL, 0);
   p.PREF_M    = strtoul(argv[7], NULL, 0);
   const char *trace_file = argv[8];

   FILE *fp = fopen(trace_file, "r");
   if (!fp) { printf("Error: Unable to open file %s\n", trace_file); return 1; }

   printf("===== Simulator configuration =====\n");
   printf("BLOCKSIZE:  %u\n", p.BLOCKSIZE);
   printf("L1_SIZE:    %u\n", p.L1_SIZE);
   printf("L1_ASSOC:   %u\n", p.L1_ASSOC);
   printf("L2_SIZE:    %u\n", p.L2_SIZE);
   printf("L2_ASSOC:   %u\n", p.L2_ASSOC);
   printf("PREF_N:     %u\n", p.PREF_N);
   printf("PREF_M:     %u\n", p.PREF_M);
   printf("trace_file: %s\n", trace_file);

   /* prefetching is applied to the last-level cache only */
   int has_l2 = p.L2_SIZE > 0;
   cache_t *l2 = has_l2 ? cache_new("L2", p.L2_SIZE, p.L2_ASSOC, p.BLOCKSIZE, p.PREF_N, p.PREF_M) : NULL;
   cache_t *l1 = cache_new("L1", p.L1_SIZE, p.L1_ASSOC, p.BLOCKSIZE, has_l2 ? 0 : p.PREF_N, p.PREF_M);
   l1->next = l2;

   char rw;
   uint32_t addr;
   while (fscanf(fp, " %c %" SCNx32, &rw, &addr) == 2) {
      if (rw != 'r' && rw != 'w') { printf("Error: Unknown request type %c.\n", rw); return 1; }
      request(l1, addr >> l1->offset_bits, rw == 'w', 0);
   }
   fclose(fp);

   printf("\n");
   print_contents(l1);
   if (l2) { printf("\n"); print_contents(l2); }

   uint64_t l1_acc = l1->reads + l1->writes;
   double l1_mr = l1_acc ? (double)(l1->read_misses + l1->write_misses) / l1_acc : 0.0;
   double l2_mr = (l2 && l2->reads) ? (double)l2->read_misses / l2->reads : 0.0;

   printf("\n===== Measurements =====\n");
   printf("a. L1 reads:                   %" PRIu64 "\n", l1->reads);
   printf("b. L1 read misses:             %" PRIu64 "\n", l1->read_misses);
   printf("c. L1 writes:                  %" PRIu64 "\n", l1->writes);
   printf("d. L1 write misses:            %" PRIu64 "\n", l1->write_misses);
   printf("e. L1 miss rate:               %.4f\n", l1_mr);
   printf("f. L1 writebacks:              %" PRIu64 "\n", l1->writebacks);
   printf("g. L1 prefetches:              %" PRIu64 "\n", l1->prefetches);
   printf("h. L2 reads (demand):          %" PRIu64 "\n", l2 ? l2->reads : 0);
   printf("i. L2 read misses (demand):    %" PRIu64 "\n", l2 ? l2->read_misses : 0);
   printf("j. L2 reads (prefetch):        %" PRIu64 "\n", l2 ? l2->pf_reads : 0);
   printf("k. L2 read misses (prefetch):  %" PRIu64 "\n", l2 ? l2->pf_read_misses : 0);
   printf("l. L2 writes:                  %" PRIu64 "\n", l2 ? l2->writes : 0);
   printf("m. L2 write misses:            %" PRIu64 "\n", l2 ? l2->write_misses : 0);
   printf("n. L2 miss rate:               %.4f\n", l2_mr);
   printf("o. L2 writebacks:              %" PRIu64 "\n", l2 ? l2->writebacks : 0);
   printf("p. L2 prefetches:              %" PRIu64 "\n", l2 ? l2->prefetches : 0);
   printf("q. memory traffic:             %" PRIu64 "\n", memory_traffic);
   return 0;
}
