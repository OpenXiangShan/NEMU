/***************************************************************************************
* Copyright (c) 2014-2021 Zihao Yu, Nanjing University
*
* NEMU is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#include <cpu/decode.h>
#include <cpu/cpu.h>
#include <cpu/jit.h>

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)

#define TCACHE_BB_SIZE (CONFIG_TCACHE_SIZE / 4 + 2)

typedef struct bb_t {
  Decode *s;
  struct bb_t *next;
  vaddr_t pc;
} bb_t;

enum { BB_RECORD_TYPE_NTAKEN = 1, BB_RECORD_TYPE_TAKEN };

static Decode tcache_pool[CONFIG_TCACHE_SIZE] = {};
static int tc_idx = 0;
static Decode tcache_bb_pool[TCACHE_BB_SIZE] = {};
static Decode *tcache_bb_freelist = NULL;
static bb_t bb_pool[CONFIG_BB_POOL_SIZE] = {};
static int bb_idx = 0;
static bb_t bb_list [CONFIG_BB_LIST_SIZE] = {};
static const void *g_exec_nemu_decode;

static inline Decode* tcache_entry_init(Decode *s, vaddr_t pc) {
  s->tnext = s->ntnext = NULL;
  s->type = 0;
  s->pc = pc;
  IFDEF(CONFIG_PERF_OPT_SHARE, s->snpc = pc);
  s->EHelper = g_exec_nemu_decode;
  return s;
}

static inline Decode* tcache_new(vaddr_t pc) {
  if (tc_idx == CONFIG_TCACHE_SIZE) return NULL;
  assert(tc_idx < CONFIG_TCACHE_SIZE);
  Decode *s = &tcache_pool[tc_idx];
  tc_idx ++;
  return tcache_entry_init(s, pc);
}

#ifdef CONFIG_RT_CHECK
#define tcache_bb_check(s) do { \
  int idx = s - tcache_bb_pool; \
  Assert(idx >= 0 && idx < TCACHE_BB_SIZE, "idx = %d, s = %p", idx, s); \
} while (0)
#else
#define tcache_bb_check(s)
#endif

static inline Decode* tcache_bb_new(vaddr_t pc) {
  Decode *s = tcache_bb_freelist;
  assert(s != NULL);
  tcache_bb_check(s);
  tcache_bb_check(tcache_bb_freelist->tnext);
  tcache_bb_freelist = tcache_bb_freelist->tnext;
  tcache_bb_check(tcache_bb_freelist);
  tcache_bb_check(tcache_bb_freelist->tnext);
  return tcache_entry_init(s, pc);
}

static inline void tcache_bb_free(Decode *s) {
  tcache_bb_check(s);
  tcache_bb_check(tcache_bb_freelist);
  s->tnext = tcache_bb_freelist;
  tcache_bb_freelist = s;
  tcache_bb_check(tcache_bb_freelist->tnext);
}


static inline bb_t* bb_new(Decode *s, vaddr_t pc, bb_t *next) {
  if (bb_idx == CONFIG_BB_POOL_SIZE) return NULL;
  assert(bb_idx < CONFIG_BB_POOL_SIZE);
  bb_t *bb = &bb_pool[bb_idx ++];
  bb->s = s;
  bb->pc = pc;
  bb->next = next;
  return bb;
}

static inline bb_t* bb_hash(vaddr_t pc) {
  int idx = (pc / CONFIG_ILEN_MIN) % CONFIG_BB_LIST_SIZE;
  return &bb_list[idx];
}

static struct bb_t* bb_insert(vaddr_t pc, Decode *fill) {
  bb_t *head = bb_hash(pc);
  if (head->next == (void *)-1ul) {
    if (head->pc == (vaddr_t)-1ul) {
      // first time
      head->s = fill;
      head->pc = pc;
      return head;
    }
  }
  // second time
  bb_t *bb = bb_new(head->s, head->pc, head->next);
  if (bb == NULL) return NULL;
  head->s = fill;
  head->pc = pc;
  head->next = bb;
  return head;
}

static bb_t* bb_find(vaddr_t pc) {
  bb_t *bb = bb_hash(pc);
  if (likely(bb->pc == pc)) return bb;
  bb_t *head = bb;
  do {
    bb = bb->next;
    if (bb == (void *)-1ul) return NULL;
    if (bb->pc == pc) {
      Decode *tmp_s = bb->s; vaddr_t tmp_pc = bb->pc;
      bb->s = head->s; bb->pc = head->pc;
      head->s = tmp_s; head->pc = tmp_pc;
      return head;
    }
  } while (1);
}

static void tcache_bb_fetch(Decode *_this, int is_taken, vaddr_t jpc) {
  bb_t* bb = bb_find(jpc);
  if (bb != NULL) {
    if (is_taken) { _this->tnext = bb->s; }
    else { _this->ntnext = bb->s; }
  } else {
    Decode *ret = tcache_bb_new(jpc);
    if (is_taken) { ret->type = BB_RECORD_TYPE_TAKEN; _this->tnext = ret; }
    else { ret->type = BB_RECORD_TYPE_NTAKEN; _this->ntnext = ret; }
    ret->bb_src = _this;
  }
}

static Decode ex = {};

#ifdef CONFIG_RISCV_JIT
#define JIT_ICACHE_SIZE 4096u
#define JIT_ICACHE_MASK (JIT_ICACHE_SIZE - 1u)
#define JIT_RUN_POOL_SIZE 8192u
#define JIT_RUN_MAX_LEN 32u
typedef struct {
  vaddr_t pc;
  uint64_t ctx_space;
  uint32_t gen;
  uint8_t decode_state;
  bool is_multi_neg;
  Decode *run;
  Decode pair[2];
} JitInterpSlot;

static inline bool jit_run_instr_safe(uint32_t insn) {
  /* Restrict pre-decoded runs to pure RVV data/compute instructions (never CSR,
   * vsetvl*, fence, or system ops) so earlier instructions cannot mutate
   * decode-time state (mstatus.FS/VS/MPRV, satp, vtype). */
  uint32_t op = insn & 0x7fu;
  uint32_t f3 = (insn >> 12) & 0x7u;
  if (op == 0x07u || op == 0x27u) return (f3 == 0u || f3 >= 5u);
  if (op == 0x57u) return f3 != 7u;
  return false;
}
static JitInterpSlot jit_icache[JIT_ICACHE_SIZE];
static Decode jit_run_pool[JIT_RUN_POOL_SIZE];
static unsigned jit_run_used = 0;
static uint32_t jit_icache_gen = 1;

void tcache_invalidate_jit_icache(void) {
  jit_run_used = 0;
  if (unlikely(++jit_icache_gen == 0)) {
    memset(jit_icache, 0, sizeof(jit_icache));
    jit_icache_gen = 1;
  }
}

bool tcache_in_jit_icache(const Decode *s) {
  return ((uintptr_t)s - (uintptr_t)jit_icache) < sizeof(jit_icache) ||
         ((uintptr_t)s - (uintptr_t)jit_run_pool) < sizeof(jit_run_pool);
}

bool tcache_is_jit_icache_next(const Decode *s) {
  return tcache_in_jit_icache(s) && s->EHelper == g_exec_nemu_decode;
}

void tcache_mark_jit_icache_multi_neg(const Decode *s) {
  uintptr_t off = (uintptr_t)s - (uintptr_t)jit_icache;
  if (off < sizeof(jit_icache)) {
    jit_icache[off / sizeof(JitInterpSlot)].is_multi_neg = true;
  }
}
#endif

void tcache_flush() {
  IFDEF(CONFIG_RISCV_JIT, tcache_invalidate_jit_icache());
  tc_idx = 0;
  bb_idx = 0;
  memset(bb_list, -1, sizeof(bb_list));

  int i;
  for (i = 0; i < TCACHE_BB_SIZE - 1; i ++) {
    tcache_bb_pool[i].list_next = &tcache_bb_pool[i + 1];
  }
  tcache_bb_pool[TCACHE_BB_SIZE - 1].list_next = NULL;
  tcache_bb_freelist = &tcache_bb_pool[0];
  IFDEF(CONFIG_RISCV_JIT, ex.tnext = NULL);
}

enum { TCACHE_BB_BUILDING, TCACHE_RUNNING };
static int tcache_state = TCACHE_RUNNING;
static Decode *bb_now = NULL, *bb_now_record = NULL;

__attribute__((noinline))
Decode* tcache_jr_fetch(Decode *s, vaddr_t jpc) {
  s->ntnext = s->tnext;
  tcache_bb_fetch(s, true, jpc);
  return s->tnext;
}

static inline void tcache_patch_and_free(Decode *bb_record, Decode *bb) {
  Decode *src = bb_record->bb_src;
  if (bb_record->type == BB_RECORD_TYPE_TAKEN)  { src->tnext = bb; }
  if (bb_record->type == BB_RECORD_TYPE_NTAKEN) { src->ntnext = bb; }
  tcache_bb_free(bb_record);
}

__attribute__((noinline))
Decode* tcache_decode(Decode *s) {
  static int idx_in_bb = 0;
  vaddr_t thispc = s->pc;

  if (tcache_state == TCACHE_RUNNING) {  // start of a basic block
    // first check whether this basic block is already decoded
    bb_t *bb = bb_find(thispc);
    if (bb != NULL) { // already decoded
      tcache_patch_and_free(s, bb->s);
      return bb->s;
    }

    Decode *old = s;
    s = tcache_new(thispc);
    idx_in_bb = 1;
    if (s == NULL) { goto full; }

    bb_now_record = old;
    bb_now = s;
    tcache_state = TCACHE_BB_BUILDING;
  }

  save_globals(s);
  s->idx_in_bb = idx_in_bb;
  fetch_decode(s, thispc); // note that exception may happen!

  if (s->type == INSTR_TYPE_N) {
    Decode *next = tcache_new(s->snpc);
    if (next == NULL) { goto full; }
    assert(next == s + 1);
  } else {
    // the end of the basic block
    bb_t *ret = bb_insert(bb_now->pc, bb_now);
    if (ret == NULL) { goto full; } // basic block list is full
    tcache_patch_and_free(bb_now_record, bb_now);
    bb_now = bb_now_record = NULL;

    switch (s->type) {
      case INSTR_TYPE_J: tcache_bb_fetch(s, true, s->jnpc); break;
      case INSTR_TYPE_B:
        tcache_bb_fetch(s, true, s->jnpc);
        tcache_bb_fetch(s, false, s->snpc + MUXDEF(__ISA_mips32__, 4, 0));
        break;
      case INSTR_TYPE_I: s->tnext = s->ntnext = s; break; // update dynamically
      default: assert(0);
    }
    tcache_state = TCACHE_RUNNING;
  }

  idx_in_bb ++;
  return s;

full:
  tcache_flush();
  s = tcache_bb_new(thispc); // decode this instruction again
  s->idx_in_bb = idx_in_bb;
  save_globals(s);
  bb_now = bb_now_record = NULL;
  tcache_state = TCACHE_RUNNING;
  longjmp_context(NEMU_EXEC_AGAIN);
}

void tcache_handle_exception(vaddr_t jpc) {
  tcache_bb_fetch(&ex, true, jpc);
  save_globals(ex.tnext);
  tcache_state = TCACHE_RUNNING;
}

#ifdef CONFIG_RISCV_JIT
bool tcache_is_running(void) {
  return tcache_state == TCACHE_RUNNING;
}

static bool tcache_bb_has_headroom(int need) {
  Decode *p = tcache_bb_freelist;
  for (int i = 0; i < need; ++i) {
    if (p == NULL) return false;
    p = p->tnext;
  }
  return p != NULL;
}

Decode *tcache_park_pc(vaddr_t pc) {
  if (bb_now != NULL) {
    tc_idx = (int)(bb_now - tcache_pool);
    bb_now = bb_now_record = NULL;
  }
  if (ex.tnext != NULL &&
      (uintptr_t)ex.tnext - (uintptr_t)tcache_bb_pool < sizeof(tcache_bb_pool)) {
    tcache_bb_free(ex.tnext);
    ex.tnext = NULL;
  }
  if (!tcache_bb_has_headroom(8)) {
    tcache_flush();
  }
  bb_t *bb = bb_find(pc);
  if (bb != NULL) {
    save_globals(bb->s);
    tcache_state = TCACHE_RUNNING;
    return bb->s;
  }
  tcache_handle_exception(pc);
  return ex.tnext;
}

Decode *tcache_enter_pc(vaddr_t pc) {
  if (unlikely(MUXDEF(CONFIG_RVH, cpu.v, false) || cpu.mode >= MODE_M)) {
    return tcache_park_pc(pc);
  }
  if (bb_now != NULL) {
    tc_idx = (int)(bb_now - tcache_pool);
    bb_now = bb_now_record = NULL;
  }
  if (ex.tnext != NULL &&
      (uintptr_t)ex.tnext - (uintptr_t)tcache_bb_pool < sizeof(tcache_bb_pool)) {
    tcache_bb_free(ex.tnext);
    ex.tnext = NULL;
  }
  uint64_t space = jit_ctx_space_fast();
  uint8_t decode_state = jit_ctx_decode_state();
  JitInterpSlot *slot = &jit_icache[(pc >> 1) & JIT_ICACHE_MASK];
  if (likely(slot->gen == jit_icache_gen && slot->pc == pc &&
             slot->ctx_space == space && slot->decode_state == decode_state)) {
    if (unlikely(slot->is_multi_neg && slot->run == &slot->pair[0])) {
      slot->is_multi_neg = false;
      /* Build a cached slice of consecutive pure-RVV JIT_NEGATIVE INSTR_TYPE_N
       * instructions, stopping immediately at the first non-RVV/JIT-able PC or
       * page boundary. */
      if ((decode_state & 8u) != 0 &&
          jit_run_instr_safe(slot->pair[0].isa.instr.val) &&
          jit_run_used + JIT_RUN_MAX_LEN + 1u <= JIT_RUN_POOL_SIZE) {
        Decode *base = &jit_run_pool[jit_run_used];
        base[0] = slot->pair[0];
        base[0].idx_in_bb = 1;
        volatile unsigned len = 1;
        volatile vaddr_t cur = base[0].snpc;
        vaddr_t page = pc & ~(vaddr_t)0xfffu;
        int cause = 0;
        PUSH_CONTEXT(&cause);
        if (cause == 0) {
          while (len < JIT_RUN_MAX_LEN &&
                 (cur & ~(vaddr_t)0xfffu) == page &&
                 (cur & 0xfffu) <= (4096u - 4u) &&
                 jit_pc_is_negative(cur)) {
            static Decode rtmp;
            memset(&rtmp, 0, sizeof(rtmp));
            rtmp.pc = cur;
            rtmp.snpc = cur;
            rtmp.idx_in_bb = (int)(len + 1);
            save_globals(&rtmp);
            fetch_decode(&rtmp, cur);
            if (rtmp.type != INSTR_TYPE_N ||
                !jit_run_instr_safe(rtmp.isa.instr.val)) break;
            base[len] = rtmp;
            len = len + 1u;
            cur = rtmp.snpc;
          }
        }
        pop_context();
        unsigned final_len = len;
        vaddr_t final_cur = cur;
        if (cause == 0 && final_len > 1) {
          memset(&base[final_len], 0, sizeof(base[final_len]));
          base[final_len].pc = final_cur;
          base[final_len].snpc = final_cur;
          base[final_len].EHelper = g_exec_nemu_decode;
          base[final_len].idx_in_bb = 0;
          jit_run_used += final_len + 1u;
          slot->run = base;
        }
      }
    }
    Decode *entry = slot->run;
    save_globals(entry);
    tcache_state = TCACHE_RUNNING;
    return entry;
  }
  static Decode tmp;
  memset(&tmp, 0, sizeof(tmp));
  tmp.pc = pc;
  tmp.snpc = pc;
  tmp.idx_in_bb = 1;
  save_globals(&tmp);
  fetch_decode(&tmp, pc);
  if (tmp.type == INSTR_TYPE_N) {
    slot->pc = pc;
    slot->ctx_space = space;
    slot->gen = jit_icache_gen;
    slot->decode_state = decode_state;
    slot->is_multi_neg = false;
    slot->run = &slot->pair[0];
    slot->pair[0] = tmp;
    memset(&slot->pair[1], 0, sizeof(slot->pair[1]));
    slot->pair[1].pc = tmp.snpc;
    slot->pair[1].snpc = tmp.snpc;
    slot->pair[1].EHelper = g_exec_nemu_decode;
    slot->pair[1].idx_in_bb = 0;
    save_globals(&slot->pair[0]);
    tcache_state = TCACHE_RUNNING;
    return &slot->pair[0];
  }
  return tcache_park_pc(pc);
}
#endif

Decode* tcache_handle_flush(vaddr_t snpc) {
  tcache_flush();
  tcache_handle_exception(snpc);
  return ex.tnext;
}

Decode* tcache_init(const void *exec_nemu_decode, vaddr_t reset_vector) {
  tcache_flush();
  g_exec_nemu_decode = exec_nemu_decode;
  bb_now = bb_now_record = NULL;
  tcache_state = TCACHE_RUNNING;
  return tcache_bb_new(reset_vector);
}

#else // CONFIG_PERF_OPT || CONFIG_PERF_OPT_SHARE
#define SIMPLE_TCACHE_SIZE 8192
#define SIMPLE_TCACHE_WAYS 4
#define SIMPLE_TCACHE_SETS (SIMPLE_TCACHE_SIZE / SIMPLE_TCACHE_WAYS)
#define SIMPLE_TCACHE_SET_MASK (SIMPLE_TCACHE_SETS - 1)

typedef struct {
  vaddr_t pc;
  Decode s;
  int valid;
} simple_tcache_entry_t;

static simple_tcache_entry_t tcache[SIMPLE_TCACHE_SETS][SIMPLE_TCACHE_WAYS] = {0};
static uint8_t simple_tcache_next_way[SIMPLE_TCACHE_SETS] = {0};

static inline int tcache_set_idx(vaddr_t pc) {
  return (pc >> 2) & SIMPLE_TCACHE_SET_MASK;
}

static inline simple_tcache_entry_t *tcache_set(vaddr_t pc) {
  return tcache[tcache_set_idx(pc)];
}

static inline simple_tcache_entry_t *tcache_find(simple_tcache_entry_t *set, vaddr_t pc) {
  for (int way = 0; way < SIMPLE_TCACHE_WAYS; way++) {
    if (set[way].valid && set[way].pc == pc) {
      return &set[way];
    }
  }
  return NULL;
}

static inline simple_tcache_entry_t *tcache_victim(simple_tcache_entry_t *set, int set_idx) {
  for (int way = 0; way < SIMPLE_TCACHE_WAYS; way++) {
    if (!set[way].valid) {
      return &set[way];
    }
  }
  int victim = simple_tcache_next_way[set_idx];
  simple_tcache_next_way[set_idx] = (victim + 1) % SIMPLE_TCACHE_WAYS;
  return &set[victim];
}

Decode* tcache_lookup_instr(vaddr_t pc) {
  simple_tcache_entry_t *set = tcache_set(pc);
  simple_tcache_entry_t *entry = tcache_find(set, pc);
  if (entry != NULL) {
    return &entry->s;
  }
  return NULL;
}

void tcache_insert_instr(vaddr_t pc, Decode *s) {
  int set_idx = tcache_set_idx(pc);
  simple_tcache_entry_t *set = tcache[set_idx];
  simple_tcache_entry_t *entry = tcache_find(set, pc);
  if (entry == NULL) {
    entry = tcache_victim(set, set_idx);
  }
  entry->pc = pc;
  entry->valid = 1;
  memcpy(&entry->s, s, sizeof(Decode));
}

void tcache_handle_flush() {
  memset(tcache, 0, sizeof(tcache));
  memset(simple_tcache_next_way, 0, sizeof(simple_tcache_next_way));
}
#endif
