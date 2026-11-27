// Fixed-capacity ring of telemetry samples with per-boot sequence numbers (tools v2 section 1).
// No Arduino headers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// 16 bytes (a 2400-sample ring is 37.5 KB). t_ms is the low 32 bits of the monotonic clock: ages are computed with
// wrapping 32-bit subtraction, which is exact for anything younger than 49 days (the ring holds minutes).
struct Sample {
    uint32_t seq = 0;      // 1.. per boot, assigned by the ring
    uint32_t t_ms = 0;     // capture time (low 32 bits of the clock)
    uint16_t v_out = 0;    // raw 0.01 V
    uint16_t i_out = 0;    // raw 0.01 A
    uint16_t p_out = 0;    // raw 0.1 W
    uint8_t flags = 0;     // bit0 output_on, bit1 CC, bits2-3 fault code (0,1,2, 3=other)
    uint8_t fault = 0;     // the exact fault register value (saturated at 255); fills the former padding byte, sizeof stays 16
};

struct SampleQuery {
    uint32_t latest_seq = 0;   // 0: nothing stored
    uint32_t oldest_seq = 0;
    uint32_t dropped = 0;      // samples newer than `since` that were already overwritten
    std::vector<uint32_t> seqs;   // selected samples, oldest first
};

class SampleRing {
public:
    explicit SampleRing(size_t capacity) : buf_(capacity ? capacity : 1) {}
    void push(Sample s) {
        s.seq = nextSeq_++;
        buf_[head_] = s;
        head_ = (head_ + 1) % buf_.size();
        if (count_ < buf_.size()) ++count_;
    }
    size_t size() const { return count_; }
    size_t capacity() const { return buf_.size(); }
    // idx 0 = newest, size()-1 = oldest
    const Sample& fromNewest(size_t idx) const {
        return buf_[(head_ + buf_.size() - 1 - idx) % buf_.size()];
    }
    // Sample by sequence number; seq must lie in [oldest, latest] (see query()).
    const Sample& bySeq(uint32_t seq) const { return fromNewest((size_t)(latestSeq() - seq)); }
    uint32_t latestSeq() const { return count_ ? nextSeq_ - 1 : 0; }
    // The sequence counter is per boot and never reused, so clear() does not reset it.
    void clear() { head_ = 0; count_ = 0; }

    // Select samples. Without `since`: the newest `count` at stride `step`. With `since`: samples with seq > since,
    // oldest first, at most `count` (step ignored); if since > latest (the device rebooted) the newest `count`.
    SampleQuery query(size_t count, size_t step, bool hasSince, uint32_t since) const {
        SampleQuery q;
        q.latest_seq = latestSeq();
        q.oldest_seq = count_ ? q.latest_seq - (uint32_t)count_ + 1 : 0;
        if (count_ == 0 || count == 0) return q;
        if (step < 1) step = 1;
        if (hasSince && since <= q.latest_seq) {
            uint32_t start = since + 1;
            if (start < q.oldest_seq) {
                q.dropped = q.oldest_seq - start;
                start = q.oldest_seq;
            }
            for (uint32_t s = start; s <= q.latest_seq && q.seqs.size() < count; s++) q.seqs.push_back(s);
            return q;
        }
        if (hasSince) step = 1;                 // reboot case: newest `count`, no stride
        std::vector<uint32_t> rev;
        for (size_t k = 0; k < count; k++) {
            uint64_t back = (uint64_t)k * step;
            if (back >= count_) break;
            rev.push_back(q.latest_seq - (uint32_t)back);
        }
        q.seqs.assign(rev.rbegin(), rev.rend());
        return q;
    }

private:
    std::vector<Sample> buf_;
    size_t head_ = 0;
    size_t count_ = 0;
    uint32_t nextSeq_ = 1;
};
