// Sample ring: seq numbers, since/dropped semantics (tools v2 section 1). Pure logic, no controller.
#include <unity.h>
#include <vector>
#include "sample_ring.h"

void setUp() {}
void tearDown() {}

static void fill(SampleRing& r, int n) {
    for (int i = 0; i < n; i++) {
        Sample s;
        s.t_ms = 1000 + 200 * i;
        s.v_out = (uint16_t)(100 + i);
        r.push(s);
    }
}
static void expectSeqs(std::vector<uint32_t> want, const SampleQuery& q) {
    TEST_ASSERT_EQUAL(want.size(), q.seqs.size());
    for (size_t i = 0; i < want.size(); i++) TEST_ASSERT_EQUAL_UINT32(want[i], q.seqs[i]);
}

void test_sizeof_sample_is_compact() {
    TEST_ASSERT_TRUE_MESSAGE(sizeof(Sample) <= 16, "a ring of 1200 must stay near 18.75 KB");
}
void test_empty_ring() {
    SampleRing r(5);
    SampleQuery q = r.query(50, 1, false, 0);
    TEST_ASSERT_EQUAL(0, q.latest_seq);
    TEST_ASSERT_EQUAL(0, q.oldest_seq);
    TEST_ASSERT_EQUAL(0, q.dropped);
    TEST_ASSERT_EQUAL(0, q.seqs.size());
}
void test_seq_starts_at_one_and_increments() {
    SampleRing r(5);
    fill(r, 3);
    SampleQuery q = r.query(50, 1, false, 0);
    TEST_ASSERT_EQUAL(3, q.latest_seq);
    TEST_ASSERT_EQUAL(1, q.oldest_seq);
    expectSeqs({1, 2, 3}, q);
    TEST_ASSERT_EQUAL_UINT32(1, r.bySeq(1).seq);
    TEST_ASSERT_EQUAL_UINT16(102, r.bySeq(3).v_out);
}
void test_no_since_newest_count_oldest_first() {
    SampleRing r(50);
    fill(r, 20);
    expectSeqs({16, 17, 18, 19, 20}, r.query(5, 1, false, 0));
}
void test_no_since_stride_keeps_newest_last() {
    SampleRing r(50);
    fill(r, 20);
    expectSeqs({12, 14, 16, 18, 20}, r.query(5, 2, false, 0));
    expectSeqs({2, 5, 8, 11, 14, 17, 20}, r.query(50, 3, false, 0));
}
void test_since_returns_newer_oldest_first_step_ignored() {
    SampleRing r(50);
    fill(r, 20);
    SampleQuery q = r.query(100, 7, true, 15);   // step must be ignored
    expectSeqs({16, 17, 18, 19, 20}, q);
    TEST_ASSERT_EQUAL(0, q.dropped);
}
void test_since_count_limits_from_the_oldest_side() {
    SampleRing r(50);
    fill(r, 20);
    SampleQuery q = r.query(3, 1, true, 10);
    expectSeqs({11, 12, 13}, q);
    TEST_ASSERT_EQUAL(0, q.dropped);
    TEST_ASSERT_EQUAL(20, q.latest_seq);
    // the recorder continues from the last seq it got
    expectSeqs({14, 15, 16}, r.query(3, 1, true, 13));
}
void test_since_equal_latest_is_empty() {
    SampleRing r(50);
    fill(r, 20);
    SampleQuery q = r.query(50, 1, true, 20);
    TEST_ASSERT_EQUAL(0, q.seqs.size());
    TEST_ASSERT_EQUAL(0, q.dropped);
}
void test_since_beyond_latest_means_reboot_returns_newest_count_dropped_zero() {
    SampleRing r(50);
    fill(r, 20);
    SampleQuery q = r.query(4, 1, true, 5000);
    expectSeqs({17, 18, 19, 20}, q);
    TEST_ASSERT_EQUAL(0, q.dropped);
}
void test_dropped_counts_overwritten_samples() {
    SampleRing r(5);
    fill(r, 12);                                  // latest 12, oldest 8 (1..7 overwritten)
    SampleQuery q = r.query(50, 1, true, 3);
    TEST_ASSERT_EQUAL(12, q.latest_seq);
    TEST_ASSERT_EQUAL(8, q.oldest_seq);
    TEST_ASSERT_EQUAL(4, q.dropped);              // seq 4,5,6,7 are gone
    expectSeqs({8, 9, 10, 11, 12}, q);
    SampleQuery q2 = r.query(2, 1, true, 3);
    TEST_ASSERT_EQUAL(4, q2.dropped);
    expectSeqs({8, 9}, q2);
}
void test_dropped_zero_when_since_is_just_before_oldest() {
    SampleRing r(5);
    fill(r, 12);
    SampleQuery q = r.query(50, 1, true, 7);
    TEST_ASSERT_EQUAL(0, q.dropped);
    expectSeqs({8, 9, 10, 11, 12}, q);
}
void test_since_zero_on_overwritten_ring() {
    SampleRing r(5);
    fill(r, 12);
    SampleQuery q = r.query(50, 1, true, 0);
    TEST_ASSERT_EQUAL(7, q.dropped);
}
void test_seq_continues_across_wraparound_of_the_buffer() {
    SampleRing r(3);
    fill(r, 10);
    TEST_ASSERT_EQUAL_UINT32(10, r.bySeq(10).seq);
    TEST_ASSERT_EQUAL_UINT16(109, r.bySeq(10).v_out);
    TEST_ASSERT_EQUAL_UINT16(107, r.bySeq(8).v_out);
}
void test_clear_does_not_reset_seq() {
    SampleRing r(5);
    fill(r, 3);
    r.clear();
    fill(r, 1);
    TEST_ASSERT_EQUAL(4, r.query(5, 1, false, 0).latest_seq);   // seq is per boot, never reused
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_sizeof_sample_is_compact);
    RUN_TEST(test_empty_ring);
    RUN_TEST(test_seq_starts_at_one_and_increments);
    RUN_TEST(test_no_since_newest_count_oldest_first);
    RUN_TEST(test_no_since_stride_keeps_newest_last);
    RUN_TEST(test_since_returns_newer_oldest_first_step_ignored);
    RUN_TEST(test_since_count_limits_from_the_oldest_side);
    RUN_TEST(test_since_equal_latest_is_empty);
    RUN_TEST(test_since_beyond_latest_means_reboot_returns_newest_count_dropped_zero);
    RUN_TEST(test_dropped_counts_overwritten_samples);
    RUN_TEST(test_dropped_zero_when_since_is_just_before_oldest);
    RUN_TEST(test_since_zero_on_overwritten_ring);
    RUN_TEST(test_seq_continues_across_wraparound_of_the_buffer);
    RUN_TEST(test_clear_does_not_reset_seq);
    return UNITY_END();
}
