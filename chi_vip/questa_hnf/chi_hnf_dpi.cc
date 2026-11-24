// Copyright (c) 2025-2026 Abdesattar Kalache <abdesattar.kalache@tuni.fi>
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

// chi_hnf_dpi.cc — the Questa end of chi_hnf_ipc.hh, as DPI-C functions
// (imported by chi-hnf's verification/cosim/hnf_cosim_pkg.sv).
//
// No C++ library beyond headers: the simulator may be built against an older
// libstdc++ than the compiler's.

#include "ipc/chi_hnf_ipc.hh"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>

using namespace gem5::ruby::chi_ipc;

static ChiHnfShmLayout *shm = nullptr;
static uint8_t         *mem = nullptr;       // the backing store
static uint64_t         mem_bytes = 0;

// Map a POSIX shm object, once it exists and is big enough.
static void *map_shm(const char *name, uint64_t min_bytes, uint64_t *bytes)
{
    int fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) return nullptr;
    struct stat st;
    void *p = nullptr;
    if (fstat(fd, &st) == 0 && (uint64_t)st.st_size >= min_bytes && st.st_size > 0) {
        p = mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) p = nullptr;
        else if (bytes) *bytes = st.st_size;
    }
    close(fd);
    return p;
}

// Line-wide DPI vectors: bit [511:0] and bit [63:0], as 32-bit words.
static void to_vec(const uint8_t *b, uint32_t *v, int bytes) { memcpy(v, b, bytes); }

static uint64_t be_bits(const uint8_t *be)
{
    uint64_t m = 0;
    for (int i = 0; i < 64; ++i) if (be[i]) m |= 1ull << i;
    return m;
}

static void be_bytes(uint64_t m, uint8_t *be)
{
    for (int i = 0; i < 64; ++i) be[i] = (m >> i) & 1 ? 0xff : 0;
}

extern "C" {

// Attach to gem5's segment, waiting up to timeout_s for it. Returns 1, or 0
// with the reason printed.
int hnf_ch_open(const char *name, int timeout_s)
{
    for (int i = 0; i < timeout_s * 100; ++i) {
        if (!shm) shm = (ChiHnfShmLayout *)map_shm(name, sizeof(ChiHnfShmLayout), nullptr);
        // `ready` from a run still alive: a segment left by one that died has
        // a pid that is gone.
        if (shm && shm->ready.load(std::memory_order_acquire)
            && (kill(shm->gem5_pid.load(), 0) == 0 || errno != ESRCH)
            && !shm->questa_done.load()) break;
        if (shm) { munmap(shm, sizeof(ChiHnfShmLayout)); shm = nullptr; }
        usleep(10000);
    }
    if (!shm) {
        printf("hnf_dpi: no segment '%s' after %d s\n", name, timeout_s);
        return 0;
    }
    if (shm->magic != HNF_MAGIC || shm->version != HNF_VERSION) {
        printf("hnf_dpi: segment '%s' is version %u, not %u\n", name, shm->version, HNF_VERSION);
        shm = nullptr;
        return 0;
    }
    if (shm->quantum_ps && shm->latency_ps < shm->quantum_ps) {
        printf("hnf_dpi: channel latency %lu ps below the quantum, %lu ps\n",
               (unsigned long)shm->latency_ps, (unsigned long)shm->quantum_ps);
        shm = nullptr;
        return 0;
    }
    shm->questa_pid.store(getpid());
    if (shm->num_ranges) {
        mem = (uint8_t *)map_shm(shm->mem_name, 1, &mem_bytes);
        if (!mem) {
            printf("hnf_dpi: no backing store '%s'\n", shm->mem_name);
            return 0;
        }
    }
    return 1;
}

// The header. An enum on the SV side (hnf_cfg_e) has the same order.
long long hnf_ch_cfg(int what)
{
    switch (what) {
      case 0:  return shm->snf_mode;
      case 1:  return shm->num_rnf;
      case 2:  return shm->hnf_nid;
      case 3:  return shm->hnf_up_nid;
      case 4:  return shm->snf_nid;
      case 5:  return shm->clk_ps;
      case 6:  return shm->quantum_ps;
      case 7:  return shm->snf_rd_latency;
      case 8:  return shm->snf_wr_latency;
      case 9:  return shm->snf_outstanding;
      case 10: return shm->snf_stress;
      case 11: return shm->snf_seed;
      case 12: case 13: case 14: return shm->rn_slots[what - 12];
      case 15: case 16: case 17: return shm->sn_slots[what - 15];
      default: return -1;
    }
}

int hnf_ch_rnf_nid(int i) { return i < ChiHnfShmLayout::MAX_RNF ? shm->rnf_nid[i] : -1; }

// The HN-F is up. A time, not a flag, so gem5 starts at the same time in every run.
void hnf_ch_ready(long long now) { shm->questa_ready_ps.store(now, std::memory_order_release); }

// 0 go on, 1 gem5 is done, -1 gem5 died.
int hnf_ch_barrier(long long time)
{
    return hnf_barrier(shm->questa_time_ps, shm->questa_seq, shm->gem5_time_ps, shm->gem5_seq,
                       shm->gem5_done, shm->gem5_pid, (uint64_t)time);
}

// With no quantum there is no barrier to say so.
int hnf_ch_done() { return shm->gem5_done.load(std::memory_order_acquire); }

void hnf_ch_close(int errors)
{
    if (!shm) return;
    shm->questa_errors.store(errors);
    shm->questa_done.store(1, std::memory_order_release);
    shm->questa_seq.fetch_add(1, std::memory_order_release);
    futex_wake(&shm->questa_seq);
}

// Records not yet taken, over every ring into Questa, and out of it.
int hnf_ch_pending()
{
    auto n = [](auto &r) { return (int)(r.head.load() - r.tail.load()); };
    return n(shm->g2q_req) + n(shm->g2q_rsp) + n(shm->g2q_dat) + n(shm->g2q_mrsp) + n(shm->g2q_mdat)
         + n(shm->g2q_crd) + n(shm->g2q_mcrd);
}

// ── Requests: from the RN-Fs; to the SN-F ──────────────────────────────────
int hnf_ch_pop_req(long long now, long long *addr, int *opcode, int *txn_id, int *src_id,
                   int *tgt_id, int *qos, int *ns, int *allow_retry, int *order, int *mem_attr,
                   int *size, int *snoop_me, int *excl, int *pcrd_type, int *exp_comp_ack,
                   int *snp_attr, int *likely_shared, int *endian, int *lpid)
{
    HnfReq r;
    if (!hnf_pop(shm->g2q_req, now, *shm, r)) return 0;
    *addr = r.f.addr;             *opcode = r.f.opcode;       *txn_id = r.f.txn_id;
    *src_id = r.f.src_id;         *tgt_id = r.f.tgt_id;       *qos = r.f.qos;
    *ns = r.f.ns;                 *allow_retry = r.f.allow_retry;
    *order = r.f.order;           *mem_attr = r.f.mem_attr;   *size = r.f.size;
    *snoop_me = r.f.snoop_me;     *excl = r.f.exc_l;          *pcrd_type = r.f.pcrd_type;
    *exp_comp_ack = r.f.exp_comp_ack;
    *snp_attr = r.snp_attr;       *likely_shared = r.likely_shared;
    *endian = r.endian;           *lpid = r.lpid;
    return 1;
}

int hnf_ch_push_mreq(long long now, long long addr, int opcode, int txn_id, int src_id, int tgt_id,
                     int qos, int ns, int allow_retry, int order, int mem_attr, int size,
                     int snoop_me, int excl, int pcrd_type, int exp_comp_ack, int snp_attr,
                     int likely_shared, int endian, int lpid, int return_nid, int return_txn_id)
{
    HnfReq r;
    memset(&r, 0, sizeof r);
    r.ps = now;
    r.f.addr = addr;              r.f.opcode = opcode;        r.f.txn_id = txn_id;
    r.f.src_id = src_id;          r.f.tgt_id = tgt_id;        r.f.qos = qos;
    r.f.ns = ns;                  r.f.allow_retry = allow_retry;
    r.f.order = order;            r.f.mem_attr = mem_attr;    r.f.size = size;
    r.f.snoop_me = snoop_me;      r.f.exc_l = excl;           r.f.pcrd_type = pcrd_type;
    r.f.exp_comp_ack = exp_comp_ack;
    r.snp_attr = snp_attr;        r.likely_shared = likely_shared;
    r.endian = endian;            r.lpid = lpid;
    r.return_nid = return_nid;    r.return_txn_id = return_txn_id;
    return shm->q2g_mreq.push(r);
}

// ── Responses ──────────────────────────────────────────────────────────────
// ring 0: the RN-Fs, 1: the SN-F.
int hnf_ch_pop_rsp(int ring, long long now, int *opcode, int *txn_id, int *src_id, int *tgt_id,
                   int *qos, int *resp, int *resp_err, int *pcrd_type, int *dbid)
{
    HnfRsp r;
    if (!hnf_pop(ring ? shm->g2q_mrsp : shm->g2q_rsp, now, *shm, r)) return 0;
    *opcode = r.f.opcode;  *txn_id = r.f.txn_id;      *src_id = r.f.src_id;  *tgt_id = r.f.tgt_id;
    *qos = r.f.qos;        *resp = r.f.resp;          *resp_err = r.f.resp_err;
    *pcrd_type = r.f.pcrd_type;                       *dbid = r.f.db_id;
    return 1;
}

int hnf_ch_push_rsp(long long now, int opcode, int txn_id, int src_id, int tgt_id, int qos,
                    int resp, int resp_err, int pcrd_type, int dbid)
{
    HnfRsp r;
    memset(&r, 0, sizeof r);
    r.ps = now;
    r.f.opcode = opcode;  r.f.txn_id = txn_id;      r.f.src_id = src_id;  r.f.tgt_id = tgt_id;
    r.f.qos = qos;        r.f.resp = resp;          r.f.resp_err = resp_err;
    r.f.pcrd_type = pcrd_type;                      r.f.db_id = dbid;
    return shm->q2g_rsp.push(r);
}

// ── Data ───────────────────────────────────────────────────────────────────
int hnf_ch_pop_dat(int ring, long long now, int *opcode, int *txn_id, int *src_id, int *tgt_id,
                   int *qos, int *resp, int *resp_err, int *dbid, int *home_nid, int *data_id,
                   int *poison, uint32_t *data, uint32_t *be)
{
    HnfDat r;
    if (!hnf_pop(ring ? shm->g2q_mdat : shm->g2q_dat, now, *shm, r)) return 0;
    *opcode = r.f.opcode;  *txn_id = r.f.txn_id;      *src_id = r.f.src_id;  *tgt_id = r.f.tgt_id;
    *qos = r.f.qos;        *resp = r.f.resp;          *resp_err = r.f.resp_err;
    *dbid = r.f.db_id;     *home_nid = r.f.home_n_id; *data_id = r.f.data_id;
    *poison = r.poison;
    to_vec(r.f.data, data, 64);
    uint64_t m = be_bits(r.f.be);
    memcpy(be, &m, 8);
    return 1;
}

int hnf_ch_push_dat(int ring, long long now, long long addr, int opcode, int txn_id, int src_id,
                    int tgt_id, int qos, int resp, int resp_err, int dbid, int home_nid,
                    int data_id, int data_len, int poison, const uint32_t *data, const uint32_t *be)
{
    HnfDat r;
    memset(&r, 0, sizeof r);
    r.ps = now;
    r.f.addr = addr;      r.f.opcode = opcode;      r.f.txn_id = txn_id;  r.f.src_id = src_id;
    r.f.tgt_id = tgt_id;  r.f.qos = qos;            r.f.resp = resp;      r.f.resp_err = resp_err;
    r.f.db_id = dbid;     r.f.home_n_id = home_nid; r.f.data_id = data_id;
    r.f.data_len = data_len;
    r.poison = poison;
    memcpy(r.f.data, data, 64);
    uint64_t m;
    memcpy(&m, be, 8);
    be_bytes(m, r.f.be);
    return ring ? shm->q2g_mdat.push(r) : shm->q2g_dat.push(r);
}

// ── Snoops ─────────────────────────────────────────────────────────────────
int hnf_ch_push_snp(long long now, long long addr, int opcode, int txn_id, int src_id, int tgt_id,
                    int qos, int ns, int ret_to_src, int do_not_go_to_sd)
{
    HnfSnp r;
    memset(&r, 0, sizeof r);
    r.ps = now;
    r.f.addr = addr;      r.f.opcode = opcode;      r.f.txn_id = txn_id;  r.f.src_id = src_id;
    r.f.tgt_id = tgt_id;  r.f.qos = qos;            r.f.ns = ns;
    r.f.ret_to_src = ret_to_src;                    r.f.do_not_goto_sd = do_not_go_to_sd;
    return shm->q2g_snp.push(r);
}

// ── Slots freed ────────────────────────────────────────────────────────────
// ring 0: the RN-Fs, 1: the SN-F.
int hnf_ch_pop_crd(int ring, long long now, int *nid, int *ch, int *count)
{
    HnfCrd r;
    if (!hnf_pop(ring ? shm->g2q_mcrd : shm->g2q_crd, now, *shm, r)) return 0;
    *nid = r.nid;  *ch = r.ch;  *count = r.count;
    return 1;
}

// ── The backing store (chi_snf_model) ──────────────────────────────────────
static uint8_t *mem_line(long long addr)
{
    uint64_t off;
    if (!mem || !shm->mem_offset((uint64_t)addr & ~63ull, off) || off + 64 > mem_bytes) return nullptr;
    return mem + off;
}

// 1, or 0 for an address in no memory range.
int snf_mem_read(long long addr, uint32_t *data)
{
    uint8_t *p = mem_line(addr);
    if (!p) return 0;
    to_vec(p, data, 64);
    return 1;
}

int snf_mem_write(long long addr, const uint32_t *data, const uint32_t *be)
{
    uint8_t *p = mem_line(addr);
    if (!p) return 0;
    const uint8_t *d = (const uint8_t *)data;
    for (int i = 0; i < 64; ++i) if ((be[i / 32] >> (i % 32)) & 1) p[i] = d[i];
    return 1;
}

}  // extern "C"
