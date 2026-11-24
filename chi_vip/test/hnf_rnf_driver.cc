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

// hnf_rnf_driver.cc — gem5's side of the channel without gem5: RN-Fs at
// random over chi_hnf_ipc.hh, against the RTL HN-F in Questa (or Verilator),
// and, with --snf gem5, the memory below it. Step 0 of doc/hnf_cosim_plan.md.
//
// It sends what a gem5 RN-F can, plus atomics with --snf questa, and checks
// every value that comes back.
//
// Checking. Each 8-byte word of a line has every value it was ever given, and
// `lo`, the oldest a read may still return. A word is written either in a
// cache (words 0-5 of a "cached" line, by whoever holds it Unique: lo is then
// the new value at once, since no one else can have a copy) or past the
// caches (WriteUnique, atomics: the rest), one at a time per line: until the
// write completes a read may return the old value or the new, after it only
// the new, and once a read has returned the new one no read may go back. A
// read without CompAck (ReadOnce) is over at the HN-F when its data is sent,
// so it may return anything from lo as it was when the read was issued.
// At the end every line is cleaned to memory and memory compared.
//
// Slots. What comes from the HN-F waits in an inbox of its RN-F's and channel,
// never more than the slots there are (checked), and a slot is freed when its
// flit is taken out. --slow P: the head of an inbox is left there P per cent of
// the cycles, so that the slots run out and the HN-F is held up.

#include "ipc/chi_hnf_ipc.hh"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace gem5::ruby::chi_ipc;

// CHI opcodes and encodings, as chi_pkg.sv's
enum Req : uint8_t {
    ReadShared = 0x01, ReadClean = 0x02, ReadOnce = 0x03, ReadNoSnp = 0x04, ReadUnique = 0x07,
    CleanInvalid = 0x09, CleanUnique = 0x0b, Evict = 0x0d, WriteEvictFull = 0x15,
    WriteCleanFull = 0x17, WriteUniquePtl = 0x18, WriteUniqueFull = 0x19, WriteBackFull = 0x1b,
    WriteNoSnpPtl = 0x1c, WriteNoSnpFull = 0x1d, ReadNotSharedDirty = 0x26,
    AtomicStoreAdd = 0x28, AtomicLoadAdd = 0x30, AtomicSwap = 0x38
};
enum Rsp : uint8_t {
    SnpResp = 1, CompAck = 2, RetryAck = 3, Comp = 4, CompDBIDResp = 5, DBIDResp = 6,
    PCrdGrant = 7, ReadReceipt = 8
};
enum Dat : uint8_t { SnpRespData = 1, CopyBackWrData = 2, NonCopyBackWrData = 3, CompData = 4 };
enum Snp : uint8_t {
    SnpShared = 1, SnpClean = 2, SnpOnce = 3, SnpNotSharedDirty = 4, SnpUnique = 7,
    SnpCleanShared = 8, SnpCleanInvalid = 9, SnpMakeInvalid = 10
};
enum Resp : uint8_t { RI = 0, RSC = 1, RUC = 2, RSD = 3, RI_PD = 4, RSC_PD = 5, RUD_PD = 6, RSD_PD = 7 };
enum State { I, SC, UC, UD, SD };
static const char *STATE[] = {"I", "SC", "UC", "UD", "SD"};

static const uint8_t ATTR_WB = 0xd;      // allocate, cacheable, EWA
static const uint8_t ATTR_NC = 0x1;      // EWA

// ── options ────────────────────────────────────────────────────────────────
static std::string opt_shm = "/chi_hnf_0";
static int      opt_rnfs = 4, opt_ops = 2000, opt_lines = 64, opt_max = 8;
static uint64_t opt_seed = 1, opt_clk = 1000, opt_quantum = 10000, opt_latency = 10000;
static int      opt_stress = 0, opt_rd = 40, opt_wr = 20, opt_out = 32, opt_child_base = 16;
static int      opt_slow = 0;
static std::array<uint32_t, HNF_NUM_CH> opt_rn = {4, 4, 4}, opt_sn = {4, 0, 4};   // SNP/REQ, RSP, DAT
static bool     opt_gem5 = false, opt_trace = false;

static ChiHnfShmLayout *shm;
static uint8_t         *mem;
static uint64_t         now_ps = 0, cycle = 0;
static int              errors = 0;

static const uint64_t MEM_BASE = 0x80000000ull, MEM_SIZE = 64ull << 20;

static uint64_t rng;
static uint64_t rnd() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static int      urange(int n) { return (int)(rnd() % n); }
static bool     chance(int pct) { return urange(100) < pct; }

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <cstdarg>
static void fail(const char *fmt, ...)
{
    if (++errors > 20) return;
    va_list a;
    va_start(a, fmt);
    printf("  FAIL  [%lu] ", (unsigned long)now_ps);
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}

using Line = std::array<uint8_t, 64>;
static uint64_t word(const Line &l, int w) { uint64_t v; memcpy(&v, &l[w * 8], 8); return v; }
static void set_word(Line &l, int w, uint64_t v) { memcpy(&l[w * 8], &v, 8); }

// ── the scoreboard ─────────────────────────────────────────────────────────
struct Word { std::vector<uint64_t> hist; size_t lo = 0; };
enum Kind { Cached, Uncached, Private };   // how a line is written (Private: non-snoopable)
struct Book {
    Kind                kind;
    int                 owner = -1;        // Private: the one RN-F that uses it
    std::array<Word, 8> w;
    Line                priv;              // Private: its value
    bool                writing = false;   // a write past the caches is in flight
};
static std::map<uint64_t, Book> book;
static std::vector<uint64_t>    lines[3];
static std::vector<std::vector<uint64_t>> priv_lines;
static uint64_t value_ctr = 1;

static Line mem_line(uint64_t a) { Line l; memcpy(l.data(), mem + (a - MEM_BASE), 64); return l; }

// Is v, read from word w of line a, one it may return from `lo` on?
static bool word_ok(Book &b, int w, uint64_t v, size_t lo, bool raise)
{
    for (size_t k = b.w[w].hist.size(); k-- > lo;)
        if (b.w[w].hist[k] == v) {
            if (raise && k > b.w[w].lo) b.w[w].lo = k;
            return true;
        }
    return false;
}

// ── slots ──────────────────────────────────────────────────────────────────
static void free_slot(uint16_t nid, HnfSlotCh ch)
{
    HnfCrd m{};
    m.ps = now_ps;  m.nid = nid;  m.ch = ch;  m.count = 1;
    if (!(nid == shm->snf_nid ? shm->g2q_mcrd : shm->g2q_crd).push(m)) { fail("g2q_crd full"); exit(1); }
}

static size_t most_in[HNF_NUM_CH];       // the most an inbox ever held

// One channel of one node: flits not yet taken.
template <typename T>
struct Inbox {
    std::deque<T> q;
    void put(const T &m, uint32_t slots, int nid, HnfSlotCh ch)
    {
        q.push_back(m);
        if (slots && q.size() > slots) fail("node %d channel %d: %zu flits, %u slots", nid, ch, q.size(), slots);
        if (q.size() > most_in[ch]) most_in[ch] = q.size();
    }
    template <typename F> void drain(int nid, HnfSlotCh ch, F f)
    {
        while (!q.empty() && !(opt_slow && chance(opt_slow))) {
            T m = q.front();
            q.pop_front();
            f(m);
            free_slot(nid, ch);
        }
    }
};

// ── RN-Fs ──────────────────────────────────────────────────────────────────
struct Op {
    HnfReq   req;
    uint64_t line;
    bool     retried = false;
    uint8_t  crd_type = 0;
    Line     buf{};
    int      beats = 0, need = 0;
    Line     wdata{};
    std::array<uint8_t, 64> be{};
    bool     data_sent = false, comp = false;
    size_t   lo[8];
    uint64_t born;
    uint64_t atomic_old = 0;
    bool     store_after = false;          // write the line once it is Unique
};

struct Rnf {
    int      id;
    uint16_t nid;
    std::map<uint64_t, State> st;
    std::map<uint64_t, Line>  data;
    std::map<int, Op>         ops;         // by TxnID
    std::map<uint64_t, int>   busy;        // line -> TxnID
    std::map<int, int>        credit;      // by PCrdType
    int issued = 0, txn_next = 0;
    Inbox<HnfRsp> in_rsp;
    Inbox<HnfDat> in_dat;
    Inbox<HnfSnp> in_snp;
    State state(uint64_t a) { auto i = st.find(a); return i == st.end() ? I : i->second; }
};
static std::vector<Rnf> rnfs;

struct { long reads, stores, loads, snoops, snoop_data, wb, uncached, atomics, retries, nosnp; } n;

static int beats_of(int size) { int b = 1 << size; return b <= 32 ? 1 : 2; }

static void push_rsp(Rnf &r, Rsp op, int txn, int tgt, uint8_t resp)
{
    HnfRsp m{};
    m.ps = now_ps;  m.f.opcode = op;  m.f.txn_id = txn;  m.f.src_id = r.nid;  m.f.tgt_id = tgt;
    m.f.resp = resp;
    if (!shm->g2q_rsp.push(m)) { fail("g2q_rsp full"); exit(1); }
}

// A data message, its beats in either order.
static void push_dat(Rnf &r, Dat op, int txn, int tgt, uint8_t resp, const Line &d,
                     const uint8_t *be, uint64_t addr, int size)
{
    int first = size >= 6 ? 0 : (int)((addr & 63) & ~((1ull << size) - 1)) / 32;
    int cnt = beats_of(size);
    bool rev = chance(30);
    for (int k = 0; k < cnt; ++k) {
        int b = first + (rev ? cnt - 1 - k : k);
        HnfDat m{};
        m.ps = now_ps;  m.f.addr = addr;  m.f.opcode = op;  m.f.txn_id = txn;  m.f.src_id = r.nid;
        m.f.tgt_id = tgt;  m.f.resp = resp;  m.f.data_id = b * 2;  m.f.data_len = 32;
        for (int i = b * 32; i < b * 32 + 32; ++i) {
            m.f.data[i] = be && !be[i] ? 0 : d[i];
            m.f.be[i]   = be ? be[i] : 0xff;
        }
        if (!shm->g2q_dat.push(m)) { fail("g2q_dat full"); exit(1); }
    }
}

static void send_req(Rnf &r, Op &op)
{
    op.req.ps = now_ps;
    if (opt_trace) printf("%lu rnf %d req %02x %lx txn %d\n", (unsigned long)now_ps, r.id,
                          op.req.f.opcode, (unsigned long)op.req.f.addr, op.req.f.txn_id);
    if (!shm->g2q_req.push(op.req)) { fail("g2q_req full"); exit(1); }
}

static Op &issue(Rnf &r, Req opc, uint64_t addr, int size, uint8_t attr, bool snoopable, bool ack,
                 bool snoop_me = false)
{
    while (r.ops.count(r.txn_next)) r.txn_next = (r.txn_next + 1) & 0xff;
    int t = r.txn_next;
    r.txn_next = (t + 1) & 0xff;
    Op &op = r.ops[t];
    op.req = HnfReq{};
    auto &f = op.req.f;
    f.addr = addr;  f.opcode = opc;  f.txn_id = t;  f.src_id = r.nid;  f.tgt_id = shm->hnf_nid;
    f.allow_retry = 1;  f.mem_attr = attr;  f.size = size;  f.exp_comp_ack = ack;  f.snoop_me = snoop_me;
    op.req.snp_attr = snoopable;
    op.line = addr & ~63ull;
    op.need = beats_of(size);
    op.born = cycle;
    Book &b = book[op.line];
    for (int w = 0; w < 8; ++w) op.lo[w] = b.w[w].lo;
    r.busy[op.line] = t;
    r.issued++;
    send_req(r, op);
    return op;
}

static void done(Rnf &r, int t)
{
    r.busy.erase(r.ops[t].line);
    r.ops.erase(t);
}

// A store by the RN-F that holds the line Unique.
static void store(Rnf &r, uint64_t a)
{
    Book &b = book[a];
    int w = urange(6);
    uint64_t v = (uint64_t)(r.id + 1) << 56 | (a & 0xffffff) << 28 | value_ctr++;
    b.w[w].hist.push_back(v);
    b.w[w].lo = b.w[w].hist.size() - 1;
    set_word(r.data[a], w, v);
    r.st[a] = UD;
    n.stores++;
}

// A coherent read's data, or a hit in the cache: each word one that may be
// there now.
static void check_line(Rnf &r, uint64_t a, const Line &d, const char *what)
{
    Book &b = book[a];
    for (int w = 0; w < 8; ++w)
        if (!word_ok(b, w, word(d, w), b.w[w].lo, true))
            fail("rnf %d %s of %lx word %d: %016lx, latest %016lx", r.id, what, (unsigned long)a, w,
                 (unsigned long)word(d, w), (unsigned long)b.w[w].hist.back());
}

// Start something at random. False if nothing could be.
static bool start(Rnf &r)
{
    if ((int)r.ops.size() >= opt_max) return false;
    int pick = urange(100);
    if (pick < 10) {                                              // non-snoopable
        uint64_t a = priv_lines[r.id][urange(priv_lines[r.id].size())];
        if (r.busy.count(a)) return false;
        Book &b = book[a];
        n.nosnp++;
        if (chance(40)) {
            int sz = chance(50) ? 6 : 3 + urange(3);
            uint64_t ad = a + (urange(64) & ~((1 << sz) - 1));
            issue(r, ReadNoSnp, ad, sz, ATTR_NC, false, false);
        } else {
            bool full = chance(40);
            int sz = full ? 6 : 2 + urange(5);
            uint64_t ad = a + (urange(64) & ~((1 << sz) - 1));
            // Without early acknowledge at times: Comp only from memory.
            Op &op = issue(r, full ? WriteNoSnpFull : WriteNoSnpPtl, ad, sz,
                           chance(50) ? ATTR_NC : 0, false, false);
            for (int i = (int)(ad - a); i < (int)(ad - a) + (1 << sz); ++i) {
                op.wdata[i] = (uint8_t)rnd();
                op.be[i] = full || chance(70) ? 0xff : 0;
                if (op.be[i]) b.priv[i] = op.wdata[i];
            }
        }
        return true;
    }
    if (pick < 25) {                                              // past the caches
        bool unc = chance(50);
        auto &set = lines[unc ? Uncached : Cached];
        uint64_t a = set[urange(set.size())];
        Book &b = book[a];
        if (r.busy.count(a)) return false;
        if (chance(40)) {
            if (r.state(a) != I) return false;
            bool part = chance(30);
            int sz = part ? 3 : 6;
            issue(r, ReadOnce, a + (part ? 8 * urange(8) : 0), sz, ATTR_WB, true, false);
            return true;
        }
        if (b.writing) return false;
        int w = unc ? urange(8) : 6 + urange(2);
        uint64_t old = b.w[w].hist.back();
        if (!opt_gem5 && chance(40)) {                            // atomic, with SnoopMe
            static const Req kinds[] = {AtomicStoreAdd, AtomicLoadAdd, AtomicSwap};
            Req k = kinds[urange(3)];
            uint64_t opd = (uint64_t)(r.id + 1) << 48 | value_ctr++;
            Op &op = issue(r, k, a + 8 * w, 3, ATTR_WB, true, false, true);
            for (int i = 0; i < 8; ++i) { op.be[w * 8 + i] = 0xff; }
            set_word(op.wdata, w, opd);
            op.atomic_old = old;
            b.w[w].hist.push_back(k == AtomicSwap ? opd : old + opd);
            b.writing = true;
            n.atomics++;
            return true;
        }
        if (r.state(a) != I) return false;
        bool full = unc && chance(40);
        Op &op = issue(r, full ? WriteUniqueFull : WriteUniquePtl, full ? a : a + 8 * w, full ? 6 : 3,
                       ATTR_WB, true, chance(50));
        for (int x = 0; x < 8; ++x) {
            if (!full && x != w) continue;
            uint64_t v = (uint64_t)(r.id + 0x81) << 56 | (a & 0xffffff) << 28 | value_ctr++;
            b.w[x].hist.push_back(v);
            set_word(op.wdata, x, v);
            for (int i = 0; i < 8; ++i) op.be[x * 8 + i] = 0xff;
        }
        b.writing = true;
        n.uncached++;
        return true;
    }
    // Cacheable lines; those written past the caches are only read here.
    bool unc = chance(15);
    auto &set = lines[unc ? Uncached : Cached];
    uint64_t a = set[urange(set.size())];
    // As often as not one it has already, or with this many lines it would
    // seldom do anything but read.
    for (int k = 0; k < 8 && chance(60) && r.state(a) == I; ++k) a = set[urange(set.size())];
    if (r.busy.count(a)) return false;
    State s = r.state(a);
    if (s == I) {
        if (unc || chance(50)) {
            static const Req kinds[] = {ReadShared, ReadNotSharedDirty, ReadClean};
            issue(r, kinds[urange(3)], a, 6, ATTR_WB, true, true);
        } else {
            issue(r, ReadUnique, a, 6, ATTR_WB, true, true).store_after = true;
        }
        n.reads++;
        return true;
    }
    if (chance(25)) {                                             // give it up
        if (s == UD || s == SD) {
            issue(r, chance(75) ? WriteBackFull : WriteCleanFull, a, 6, ATTR_WB, true, false);
            n.wb++;
        } else if (s == UC && chance(50)) {
            issue(r, WriteEvictFull, a, 6, ATTR_WB, true, false);
            n.wb++;
        } else {
            r.st[a] = I;                                          // dropped at issue
            issue(r, Evict, a, 6, ATTR_WB, true, false);
        }
        return true;
    }
    if (!unc && chance(50)) {
        if (s == UC || s == UD) { store(r, a); return true; }
        issue(r, CleanUnique, a, 6, ATTR_WB, true, true).store_after = true;
        return true;
    }
    check_line(r, a, r.data[a], "load");
    n.loads++;
    return true;
}

static int find_rnf(uint16_t nid, const char *what)
{
    for (auto &r : rnfs) if (r.nid == nid) return r.id;
    fail("%s for node %d, which is no RN-F", what, nid);
    return -1;
}

static Op *find_op(Rnf &r, int t, const char *what)
{
    auto i = r.ops.find(t);
    if (i != r.ops.end()) return &i->second;
    fail("rnf %d: %s for TxnID %d, not in use", r.id, what, t);
    return nullptr;
}

static bool is_atomic(uint8_t o) { return o >= 0x28 && o <= 0x39; }
static bool is_uncached(uint8_t o) { return o == WriteUniquePtl || o == WriteUniqueFull || is_atomic(o); }

// A write past the caches has completed: only its value may be read now.
static void commit(Op &op)
{
    Book &b = book[op.line];
    for (int w = 0; w < 8; ++w) b.w[w].lo = b.w[w].hist.size() - 1;
    b.writing = false;
}

static void on_dat(const HnfDat &m)
{
    int c = find_rnf(m.f.tgt_id, "data");
    if (c < 0) return;
    Rnf &r = rnfs[c];
    if (m.f.opcode != CompData) { fail("rnf %d: DAT opcode %d", c, m.f.opcode); return; }
    Op *op = find_op(r, m.f.txn_id, "CompData");
    if (!op) return;
    if (m.f.resp_err) fail("rnf %d: CompData of %lx with RespErr %d", c, (unsigned long)op->line, m.f.resp_err);
    for (int i = m.f.data_id * 16; i < m.f.data_id * 16 + m.f.data_len; ++i) op->buf[i] = m.f.data[i];
    if (++op->beats < op->need) return;
    auto &f = op->req.f;
    uint64_t a = op->line;
    Book &b = book[a];
    if (f.opcode == ReadNoSnp) {
        int o = (int)(f.addr & 63);
        if (memcmp(&op->buf[o], &b.priv[o], 1 << f.size)) fail("rnf %d ReadNoSnp of %lx: wrong data", c, (unsigned long)f.addr);
        done(r, f.txn_id);
    } else if (f.opcode == ReadOnce) {
        int o = (int)(f.addr & 63);
        for (int w = o / 8; w < (o + (1 << f.size)) / 8; ++w)
            if (!word_ok(b, w, word(op->buf, w), op->lo[w], false))
                fail("rnf %d ReadOnce of %lx word %d: %016lx, stale", c, (unsigned long)a, w,
                     (unsigned long)word(op->buf, w));
        done(r, f.txn_id);
    } else if (is_atomic(f.opcode)) {
        int w = (int)(f.addr & 63) / 8;
        if (word(op->buf, w) != op->atomic_old)
            fail("rnf %d atomic %02x of %lx: found %016lx, not %016lx", c, f.opcode, (unsigned long)f.addr,
                 (unsigned long)word(op->buf, w), (unsigned long)op->atomic_old);
        commit(*op);
        done(r, f.txn_id);
    } else {
        State s = m.f.resp == RSC ? SC : m.f.resp == RUC ? UC : m.f.resp == RUD_PD ? UD
                  : m.f.resp == RSD_PD ? SD : I;
        if (s == I || (f.opcode == ReadUnique && s != UC && s != UD))
            fail("rnf %d read %02x of %lx: granted %d", c, f.opcode, (unsigned long)a, m.f.resp);
        check_line(r, a, op->buf, "read");
        r.data[a] = op->buf;
        r.st[a] = s;
        push_rsp(r, CompAck, m.f.db_id, m.f.home_n_id, 0);
        if (op->store_after && (s == UC || s == UD)) store(r, a);
        done(r, f.txn_id);
    }
}

static void write_data(Rnf &r, Op &op, int tgt, int dbid)
{
    auto &f = op.req.f;
    push_dat(r, NonCopyBackWrData, dbid, tgt, RI, op.wdata, op.be.data(), f.addr, f.size);
    op.data_sent = true;
}

static void on_rsp(const HnfRsp &m)
{
    int c = find_rnf(m.f.tgt_id, "a response");
    if (c < 0) return;
    Rnf &r = rnfs[c];
    if (m.f.opcode == PCrdGrant) { r.credit[m.f.pcrd_type]++; return; }
    Op *op = find_op(r, m.f.txn_id, "a response");
    if (!op) return;
    auto &f = op->req.f;
    uint64_t a = op->line;
    if (m.f.resp_err) fail("rnf %d %02x of %lx: RespErr %d", c, f.opcode, (unsigned long)a, m.f.resp_err);
    switch (m.f.opcode) {
      case RetryAck:
        if (!f.allow_retry) fail("rnf %d: RetryAck to a request without AllowRetry", c);
        op->retried = true;
        op->crd_type = m.f.pcrd_type;
        n.retries++;
        break;
      case Comp:
        if (f.opcode == CleanUnique) {
            State s = r.state(a);
            // A copy a snoop took meanwhile leaves nothing (the UCE line dropped).
            if (s == SC) r.st[a] = UC;
            if (s == SD) r.st[a] = UD;
            push_rsp(r, CompAck, m.f.db_id, m.f.src_id, 0);
            if (op->store_after && r.state(a) != I) store(r, a);
            done(r, f.txn_id);
        } else if (f.opcode == Evict || f.opcode == CleanInvalid) {
            done(r, f.txn_id);
        } else {                                   // a write's, or AtomicStore's
            op->comp = true;
            if (is_uncached(f.opcode)) commit(*op);
            if (op->data_sent) {
                if (f.exp_comp_ack) push_rsp(r, CompAck, m.f.db_id, m.f.src_id, 0);
                done(r, f.txn_id);
            } else {
                fail("rnf %d %02x of %lx: Comp before DBIDResp", c, f.opcode, (unsigned long)a);
            }
        }
        break;
      case CompDBIDResp:
      case DBIDResp:
        if (f.opcode == WriteBackFull || f.opcode == WriteEvictFull || f.opcode == WriteCleanFull) {
            // The data goes in the state the line is in by now.
            State s = r.state(a);
            uint8_t resp = s == UD ? RUD_PD : s == SD ? RSD_PD : s == UC ? RUC : s == SC ? RSC : RI;
            static const std::array<uint8_t, 64> none{};
            Line zero{};
            push_dat(r, CopyBackWrData, m.f.db_id, m.f.src_id, resp, s == I ? zero : r.data[a],
                     s == I ? none.data() : nullptr, a, 6);
            if (f.opcode == WriteCleanFull) r.st[a] = s == UD ? UC : s == SD ? SC : s;
            else r.st[a] = I;
            if (m.f.opcode != CompDBIDResp) fail("rnf %d: CopyBack answered DBIDResp", c);
            done(r, f.txn_id);
            break;
        }
        write_data(r, *op, m.f.src_id, m.f.db_id);
        if (m.f.opcode == CompDBIDResp) {
            if (is_uncached(f.opcode)) commit(*op);
            if (f.exp_comp_ack) push_rsp(r, CompAck, m.f.db_id, m.f.src_id, 0);
            done(r, f.txn_id);
        }
        break;
      default:
        fail("rnf %d: response %d", c, m.f.opcode);
    }
}

static void on_snp(const HnfSnp &m)
{
    int c = find_rnf(m.f.tgt_id, "a snoop");
    if (c < 0) return;
    Rnf &r = rnfs[c];
    uint64_t a = m.f.addr & ~63ull;
    State s = r.state(a), nxt = s;
    bool dirty = s == UD || s == SD, data = dirty;
    uint8_t resp = RI;
    n.snoops++;
    switch (m.f.opcode) {
      case SnpShared: case SnpClean: case SnpNotSharedDirty:
        nxt = s == I ? I : SC;
        resp = s == I ? RI : dirty ? RSC_PD : RSC;
        if (s == UC) data = chance(50);                // gem5 returns a Unique clean line's data
        if (s == SC) data = m.f.ret_to_src;
        break;
      case SnpCleanShared:
        nxt = s == UD ? UC : s == SD ? SC : s;
        resp = s == UD ? RUD_PD : s == SD ? RSC_PD : s == UC ? RUC : s == SC ? RSC : RI;
        break;
      case SnpUnique:
        nxt = I;
        resp = dirty ? RI_PD : RI;
        if (s == UC) data = chance(50);
        if (s == SC) data = m.f.ret_to_src;
        break;
      case SnpCleanInvalid:
        nxt = I;
        resp = dirty ? RI_PD : RI;
        break;
      case SnpMakeInvalid:
        nxt = I;
        data = false;
        break;
      default:
        fail("rnf %d: snoop %d", c, m.f.opcode);
    }
    if (opt_trace) printf("%lu rnf %d snoop %d %lx in %s\n", (unsigned long)now_ps, c, m.f.opcode,
                          (unsigned long)a, STATE[s]);
    if (data) {
        n.snoop_data++;
        push_dat(r, SnpRespData, m.f.txn_id, m.f.src_id, resp, r.data[a], nullptr, a, 6);
    } else {
        push_rsp(r, SnpResp, m.f.txn_id, m.f.src_id, resp);
    }
    r.st[a] = nxt;
}

// ── the memory, with the SN-F "in gem5" ────────────────────────────────────
struct MemTxn { HnfReq req; uint64_t due; int beats = 0; };
static std::deque<MemTxn>      mq;            // reads, in order of arrival
static std::map<int, MemTxn>   mw;            // writes, by DBID
static std::deque<uint16_t>    m_owed;
static int m_used = 0, m_promised = 0, m_dbid = 0;
static long m_reads = 0, m_writes = 0, m_retry = 0;

static void mem_rsp(Rsp op, const HnfReq &q, int dbid)
{
    HnfRsp m{};
    m.ps = now_ps;  m.f.opcode = op;  m.f.src_id = shm->snf_nid;  m.f.tgt_id = q.f.src_id;
    m.f.txn_id = op == PCrdGrant ? 0 : q.f.txn_id;  m.f.db_id = dbid;
    if (!shm->g2q_mrsp.push(m)) { fail("g2q_mrsp full"); exit(1); }
}

static bool write_pending(uint64_t line)
{
    for (auto &w : mw) if ((w.second.req.f.addr & ~63ull) == line) return true;
    return false;
}

static void memory()
{
    static Inbox<HnfReq> in_req;
    static Inbox<HnfDat> in_dat;
    HnfReq got;
    while (hnf_pop(shm->q2g_mreq, now_ps, *shm, got)) in_req.put(got, opt_sn[HNF_CH_REQ], shm->snf_nid, HNF_CH_REQ);
    HnfDat gotd;
    while (hnf_pop(shm->q2g_mdat, now_ps, *shm, gotd)) in_dat.put(gotd, opt_sn[HNF_CH_DAT], shm->snf_nid, HNF_CH_DAT);
    in_req.drain(shm->snf_nid, HNF_CH_REQ, [&](const HnfReq &q) {
        bool rd = q.f.opcode == ReadNoSnp;
        if (!rd && q.f.opcode != WriteNoSnpFull && q.f.opcode != WriteNoSnpPtl)
            fail("memory: request %02x", q.f.opcode);
        if (q.f.tgt_id != shm->snf_nid || q.snp_attr || q.f.exp_comp_ack)
            fail("memory: request %02x to node %d, SnpAttr %d, ExpCompAck %d", q.f.opcode, q.f.tgt_id,
                 q.snp_attr, q.f.exp_comp_ack);
        if (rd ? q.return_nid != q.f.src_id || q.return_txn_id != q.f.txn_id : q.return_nid || q.return_txn_id)
            fail("memory: request %02x, ReturnNID %d, ReturnTxnID %d", q.f.opcode, q.return_nid, q.return_txn_id);
        if (q.f.allow_retry && m_used + m_promised >= opt_out) {
            mem_rsp(RetryAck, q, 0);
            m_owed.push_back(q.f.src_id);
            m_retry++;
            return;
        }
        if (!q.f.allow_retry) m_promised--;
        m_used++;
        if (rd) {
            mq.push_back({q, cycle + opt_rd});
        } else {
            while (mw.count(m_dbid)) m_dbid = (m_dbid + 1) & 0xff;
            mw[m_dbid] = {q, 0};
            mem_rsp(CompDBIDResp, q, m_dbid);     // as gem5's memory controller
            m_dbid = (m_dbid + 1) & 0xff;
        }
    });
    in_dat.drain(shm->snf_nid, HNF_CH_DAT, [&](const HnfDat &d) {
        auto i = mw.find(d.f.txn_id);
        if (i == mw.end()) { fail("memory: data for DBID %d", d.f.txn_id); return; }
        uint64_t line = i->second.req.f.addr & ~63ull;
        if (line < MEM_BASE || line >= MEM_BASE + MEM_SIZE) { fail("memory: write to %lx", (unsigned long)line); return; }
        for (int k = 0; k < 64; ++k) if (d.f.be[k]) mem[line - MEM_BASE + k] = d.f.data[k];
        if (++i->second.beats == beats_of(i->second.req.f.size)) { mw.erase(i); m_used--; m_writes++; }
    });
    for (auto i = mq.begin(); i != mq.end();) {
        uint64_t line = i->req.f.addr & ~63ull;
        if (i->due > cycle || write_pending(line)) { ++i; continue; }
        if (line < MEM_BASE || line >= MEM_BASE + MEM_SIZE) fail("memory: read of %lx", (unsigned long)line);
        int size = i->req.f.size;
        int first = size >= 6 ? 0 : (int)((i->req.f.addr & 63) & ~((1ull << size) - 1)) / 32;
        for (int b = first; b < first + beats_of(size); ++b) {
            HnfDat m{};
            m.ps = now_ps;  m.f.opcode = CompData;  m.f.src_id = shm->snf_nid;
            m.f.tgt_id = i->req.return_nid;  m.f.txn_id = i->req.return_txn_id;
            m.f.home_n_id = i->req.f.src_id;  m.f.db_id = i->req.f.txn_id;
            m.f.resp = RUC;  m.f.data_id = b * 2;  m.f.data_len = 32;
            memcpy(&m.f.data[b * 32], mem + (line - MEM_BASE) + b * 32, 32);
            memset(&m.f.be[b * 32], 0xff, 32);
            if (!shm->g2q_mdat.push(m)) { fail("g2q_mdat full"); exit(1); }
        }
        i = mq.erase(i);
        m_used--;
        m_reads++;
    }
    while (!m_owed.empty() && m_used + m_promised < opt_out) {
        HnfReq w{};
        w.f.src_id = m_owed.front();
        m_owed.pop_front();
        mem_rsp(PCrdGrant, w, 0);
        m_promised++;
    }
}

// ── a cycle ────────────────────────────────────────────────────────────────
static uint64_t next_barrier;

static void tick(bool starting)
{
    now_ps += opt_clk;
    cycle++;
    if (!opt_quantum) usleep(1);           // no barrier: time here is only a count
    while (opt_quantum && now_ps >= next_barrier) {
        int s = hnf_barrier(shm->gem5_time_ps, shm->gem5_seq, shm->questa_time_ps, shm->questa_seq,
                            shm->questa_done, shm->questa_pid, next_barrier);
        if (s != 0) {
            printf("FAIL - hnf_rnf_driver: the simulator %s at %lu ps\n", s < 0 ? "died" : "ended",
                   (unsigned long)now_ps);
            exit(1);
        }
        next_barrier += opt_quantum;
    }
    if (shm->questa_done.load()) {
        printf("FAIL - hnf_rnf_driver: the simulator ended at %lu ps\n", (unsigned long)now_ps);
        exit(1);
    }
    HnfRsp rs;
    HnfDat d;
    HnfSnp sn;
    while (hnf_pop(shm->q2g_rsp, now_ps, *shm, rs)) {
        int c = find_rnf(rs.f.tgt_id, "a response");
        if (c >= 0) rnfs[c].in_rsp.put(rs, opt_rn[HNF_CH_RSP], rs.f.tgt_id, HNF_CH_RSP);
    }
    while (hnf_pop(shm->q2g_dat, now_ps, *shm, d)) {
        int c = find_rnf(d.f.tgt_id, "data");
        if (c >= 0) rnfs[c].in_dat.put(d, opt_rn[HNF_CH_DAT], d.f.tgt_id, HNF_CH_DAT);
    }
    while (hnf_pop(shm->q2g_snp, now_ps, *shm, sn)) {
        int c = find_rnf(sn.f.tgt_id, "a snoop");
        if (c >= 0) rnfs[c].in_snp.put(sn, opt_rn[HNF_CH_REQ], sn.f.tgt_id, HNF_CH_REQ);
    }
    for (auto &r : rnfs) {
        r.in_rsp.drain(r.nid, HNF_CH_RSP, on_rsp);
        r.in_dat.drain(r.nid, HNF_CH_DAT, on_dat);
        r.in_snp.drain(r.nid, HNF_CH_REQ, on_snp);
    }
    if (opt_gem5) memory();
    for (auto &r : rnfs) {
        for (auto &o : r.ops)
            if (o.second.retried && r.credit[o.second.crd_type] > 0) {
                r.credit[o.second.crd_type]--;
                o.second.retried = false;
                o.second.req.f.allow_retry = 0;
                o.second.req.f.pcrd_type = o.second.crd_type;
                send_req(r, o.second);
            }
        if (starting && r.issued < opt_ops && chance(60)) start(r);
        for (auto &o : r.ops)
            if (opt_quantum && cycle - o.second.born == 200000)
                fail("rnf %d %02x of %lx: no answer for 200000 cycles", r.id, o.second.req.f.opcode,
                     (unsigned long)o.second.line);
    }
}

static bool busy()
{
    for (auto &r : rnfs) if (!r.ops.empty()) return true;
    return false;
}

static void run_until_idle(const char *what)
{
    uint64_t limit = cycle + 400000;
    while (busy()) {
        tick(false);
        if (cycle > limit) { printf("FAIL - hnf_rnf_driver: %s does not finish\n", what); exit(1); }
    }
}

static void *make_shm(const std::string &name, uint64_t bytes)
{
    shm_unlink(name.c_str());
    int fd = shm_open(name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, bytes)) { perror(name.c_str()); exit(1); }
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    close(fd);
    return p;
}

static std::string mem_name;
static void cleanup()
{
    if (shm) {
        shm->gem5_done.store(1);
        shm->gem5_seq.fetch_add(1);
        futex_wake(&shm->gem5_seq);
    }
    shm_unlink(opt_shm.c_str());
    shm_unlink(mem_name.c_str());
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&]() -> std::string { if (++i >= argc) { printf("%s needs a value\n", a.c_str()); exit(2); } return argv[i]; };
        if      (a == "--shm")     opt_shm = val();
        else if (a == "--snf")     opt_gem5 = val() == "gem5";
        else if (a == "--rnfs")    opt_rnfs = std::stoi(val());
        else if (a == "--ops")     opt_ops = std::stoi(val());
        else if (a == "--lines")   opt_lines = std::stoi(val());
        else if (a == "--max")     opt_max = std::stoi(val());
        else if (a == "--seed")    opt_seed = std::stoull(val());
        else if (a == "--clk")     opt_clk = std::stoull(val());
        else if (a == "--quantum") opt_quantum = std::stoull(val());
        else if (a == "--latency") opt_latency = std::stoull(val());
        else if (a == "--stress")  opt_stress = std::stoi(val());
        else if (a == "--rd")      opt_rd = std::stoi(val());
        else if (a == "--wr")      opt_wr = std::stoi(val());
        else if (a == "--out")     opt_out = std::stoi(val());
        else if (a == "--slow")    opt_slow = std::stoi(val());
        else if (a == "--rn-slots" || a == "--sn-slots") {       // N, or SNP,RSP,DAT; REQ,DAT
            bool rn = a == "--rn-slots";
            std::vector<uint32_t> v;
            std::string t = val();
            for (size_t k = 0; k <= t.size();) {
                size_t e = std::min(t.find(',', k), t.size());
                v.push_back(std::stoul(t.substr(k, e - k)));
                k = e + 1;
            }
            size_t want = rn ? 3 : 2;
            if (v.size() == 1) v.assign(want, v[0]);
            if (v.size() != want) { printf("%s: one number or %zu\n", a.c_str(), want); return 2; }
            if (rn) opt_rn = {v[0], v[1], v[2]};
            else    opt_sn = {v[0], 0, v[1]};
        }
        else if (a == "--trace")   opt_trace = true;
        else { printf("unknown option %s\n", a.c_str()); return 2; }
    }
    rng = opt_seed * 0x9e3779b97f4a7c15ull | 1;
    next_barrier = opt_quantum;

    mem_name = opt_shm + "_mem";
    mem = (uint8_t *)make_shm(mem_name, MEM_SIZE);
    shm = new (make_shm(opt_shm, sizeof(ChiHnfShmLayout))) ChiHnfShmLayout();
    atexit(cleanup);

    // Lines: a page apart in fours, so that a few directory and cache sets fill.
    for (int k = 0; k < opt_lines; ++k) {
        uint64_t a = MEM_BASE + (uint64_t)(k / 8) * 0x10000 + (uint64_t)(k % 8) * 0x40;
        Kind kind = k % 5 == 4 ? Uncached : Cached;
        lines[kind].push_back(a);
        Book &b = book[a];
        b.kind = kind;
        for (int w = 0; w < 8; ++w) {
            uint64_t v = a << 8 | w;
            memcpy(mem + (a - MEM_BASE) + w * 8, &v, 8);
            b.w[w].hist.push_back(v);
        }
    }
    priv_lines.resize(opt_rnfs);
    for (int r = 0; r < opt_rnfs; ++r)
        for (int k = 0; k < 4; ++k) {
            uint64_t a = MEM_BASE + 0x1000000 + r * 0x1000 + k * 0x40;
            priv_lines[r].push_back(a);
            Book &b = book[a];
            b.kind = Private;  b.owner = r;
            for (int i = 0; i < 64; ++i) mem[a - MEM_BASE + i] = (uint8_t)rnd();
            b.priv = mem_line(a);
            for (int w = 0; w < 8; ++w) b.w[w].hist.push_back(0);
        }

    shm->magic = HNF_MAGIC;  shm->version = HNF_VERSION;
    shm->snf_mode = opt_gem5 ? HNF_SNF_GEM5 : HNF_SNF_QUESTA;
    shm->num_rnf = opt_rnfs;
    for (int r = 0; r < opt_rnfs; ++r) shm->rnf_nid[r] = opt_child_base + r;
    shm->hnf_nid = 4;  shm->hnf_up_nid = 5;  shm->snf_nid = 6;
    shm->clk_ps = opt_clk;  shm->quantum_ps = opt_quantum;  shm->latency_ps = opt_latency;
    snprintf(shm->mem_name, sizeof shm->mem_name, "%s", mem_name.c_str());
    shm->num_ranges = 1;
    shm->range[0] = {MEM_BASE, MEM_SIZE, 0};
    shm->snf_rd_latency = opt_rd;  shm->snf_wr_latency = opt_wr;  shm->snf_outstanding = opt_out;
    shm->snf_stress = opt_stress;  shm->snf_seed = (uint32_t)opt_seed;
    for (int c = 0; c < HNF_NUM_CH; ++c) { shm->rn_slots[c] = opt_rn[c];  shm->sn_slots[c] = opt_sn[c]; }
    shm->gem5_pid.store(getpid());
    shm->ready.store(1, std::memory_order_release);

    for (int r = 0; r < opt_rnfs; ++r) { rnfs.emplace_back(); rnfs[r].id = r; rnfs[r].nid = opt_child_base + r; }
    // Nothing is worth timing until the HN-F has cleared its arrays.
    for (;;) {
        uint64_t up = shm->questa_ready_ps.load(std::memory_order_acquire);
        if (up && (!opt_quantum || now_ps >= up + opt_latency)) break;
        if (opt_quantum) tick(false);
        else usleep(1000);
    }

    for (;;) {
        bool left = false;
        for (auto &r : rnfs) left |= r.issued < opt_ops;
        if (!left) break;
        tick(true);
        if (errors > 20) break;
    }
    if (errors <= 20) {
        run_until_idle("the traffic");
        // Everything to memory: RN-F 0 gives up what it has, then cleans and
        // invalidates every line, which takes it from the others by snoops.
        for (int k = 0; k < 2; ++k)
            for (uint64_t a : lines[k == 0 ? Cached : Uncached]) {
                Rnf &r = rnfs[0];
                State s = r.state(a);
                if (s == UD || s == SD) issue(r, WriteBackFull, a, 6, ATTR_WB, true, false);
                else if (s != I) { r.st[a] = I; issue(r, Evict, a, 6, ATTR_WB, true, false); }
                while ((int)r.ops.size() >= opt_max) tick(false);
            }
        run_until_idle("RN-F 0's write-backs");
        for (int k = 0; k < 2; ++k)
            for (uint64_t a : lines[k == 0 ? Cached : Uncached]) {
                issue(rnfs[0], CleanInvalid, a, 6, ATTR_WB, true, false);
                while ((int)rnfs[0].ops.size() >= opt_max) tick(false);
            }
        run_until_idle("the cleaning");
        for (int k = 0; k < 2000; ++k) tick(false);
        for (auto &e : book) {
            Line d = mem_line(e.first);
            if (e.second.kind == Private) {
                if (d != e.second.priv) fail("memory at %lx: not the last write", (unsigned long)e.first);
            } else {
                for (int w = 0; w < 8; ++w)
                    if (word(d, w) != e.second.w[w].hist.back())
                        fail("memory at %lx word %d: %016lx, not %016lx", (unsigned long)e.first, w,
                             (unsigned long)word(d, w), (unsigned long)e.second.w[w].hist.back());
            }
            for (auto &r : rnfs)
                if (r.state(e.first) != I) fail("rnf %d still has %lx", r.id, (unsigned long)e.first);
        }
    }

    // A digest of the end state: the same seed must give the same one.
    uint64_t h = 1469598103934665603ull;
    for (auto &e : book) for (uint8_t c : mem_line(e.first)) h = (h ^ c) * 1099511628211ull;

    printf("hnf_rnf_driver: %lu cycles; %ld reads, %ld loads, %ld stores, %ld write-backs, %ld past the caches, "
           "%ld atomics, %ld non-snoopable, %ld snoops (%ld with data), %ld retries\n",
           (unsigned long)cycle, n.reads, n.loads, n.stores, n.wb, n.uncached, n.atomics, n.nosnp, n.snoops,
           n.snoop_data, n.retries);
    printf("hnf_rnf_driver: at most %zu SNP, %zu RSP, %zu DAT waited at a node\n", most_in[HNF_CH_REQ],
           most_in[HNF_CH_RSP], most_in[HNF_CH_DAT]);
    if (opt_gem5) printf("hnf_rnf_driver: memory: %ld reads, %ld writes, %ld retried\n", m_reads, m_writes, m_retry);

    shm->gem5_done.store(1, std::memory_order_release);
    shm->gem5_seq.fetch_add(1, std::memory_order_release);
    futex_wake(&shm->gem5_seq);
    for (int i = 0; i < 6000 && !shm->questa_done.load(); ++i) {
        int pid = shm->questa_pid.load();
        if (kill(pid, 0) != 0 && errno == ESRCH && !shm->questa_done.load()) break;
        usleep(10000);
    }
    if (!shm->questa_done.load()) fail("the simulator did not end");
    else if (shm->questa_errors.load()) fail("the simulator found %d errors", shm->questa_errors.load());
    printf("%s - hnf_rnf_driver seed %lu: %d errors, %lu cycles, memory %016lx\n", errors ? "FAIL" : "PASS",
           (unsigned long)opt_seed, errors, (unsigned long)cycle, (unsigned long)h);
    return errors != 0;
}
