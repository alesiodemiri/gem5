/**
 * @file
 * SPP with Perceptron-based Prefetch Filtering (PPF).
 * Reference:
 *   Bhatia, E., Chacon, G., Pugsley, S., Teran, E., Gratz, P. V.,
 *   Jimenez, D. A. (2019). Perceptron-Based Prefetch Filtering. ISCA-46.
 *
 * The Signature Path Prefetcher (SignaturePathV2) proposes prefetch
 * candidates, and a hashed perceptron decides which of them to issue.
 * The perceptron replaces SPP's confidence thresholds: SPP keeps looking
 * ahead for as long as the perceptron accepts a candidate, following the
 * most confident one, so it speculates deeper than it can on its own.
 *
 * Inference: nine features of a candidate (addresses of the trigger,
 * PCs, signature, delta, confidence, lookahead depth) each index a table
 * of 5-bit weights, and the weights are summed. A sum at or above the
 * high threshold issues the prefetch into this cache. A sum between the
 * low and the high threshold prefetches into the next level, with
 * next_level_fills; without it such candidates are not issued. Either
 * way they lead the lookahead, as in the paper. A sum below the low
 * threshold drops the candidate.
 *
 * Training: an issued prefetch is recorded in the Prefetch Table, a
 * candidate refused for this cache in the Reject Table, each with the
 * features it was predicted with. A demand for a recorded prefetch
 * trains its weights up, the eviction of a recorded prefetch that was
 * never demanded trains them down, and a demand for a refused candidate
 * trains its weights up. A correct prediction whose sum is already beyond
 * the training thresholds is not trained.
 *
 * This follows the code the authors released for the 3rd Data
 * Prefetching Championship (shipped as prefetcher/ppf_dev in
 * CMU-SAFARI/Pythia), with its thresholds, feature hashes and table
 * sizes. The signature and pattern tables are those of SignaturePathV2.
 * Differences from that code:
 *  - The SPP tables are gem5's: a page's first signature is its first
 *    block offset, and the counters are halved as in SignaturePathV2.
 *  - A page's history starts from the Global History Register only when
 *    a crossing lookahead predicted the block that opens the page;
 *    otherwise a new page waits for its first delta.
 *  - The next-level fill band is issued only with next_level_fills.
 *  - Candidates are not held back when the MSHRs or the prefetch queue
 *    are full; the queue drops its oldest entries instead.
 */

#ifndef __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__
#define __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__

#include <array>
#include <cstdint>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/prefetch/signature_path_v2.hh"

namespace gem5
{

struct SignaturePathPPFPrefetcherParams;

namespace prefetch
{

class SignaturePathPPF : public SignaturePathV2
{
  protected:
    static constexpr unsigned NumFeatures = 9;

    /** What a prediction was made from, kept to train it later. */
    struct Features
    {
        /** Byte address of the access that triggered the prediction */
        Addr triggerAddr = 0;
        /** PC of that access, 0 if it had none */
        Addr pc = 0;
        /** PCs of the three accesses before it, most recent first */
        std::array<Addr, 3> pcHistory{};
        /** Distance in blocks from the triggering block to the candidate */
        int delta = 0;
        /** Signature the candidate was read from */
        signature_t signature = 0;
        /** Path confidence of the candidate, in percent */
        unsigned confidence = 0;
        /** Lookahead depth, 0 for the triggering signature */
        unsigned depth = 0;
    };

    /** An entry of the Prefetch Table or the Reject Table */
    struct FilterEntry
    {
        bool valid = false;
        /** Prefetch Table only: the block was demanded since the entry
         * was made */
        bool useful = false;
        /** Hash bits not used for the index */
        uint64_t tag = 0;
        Features features;
        /** Perceptron sum of the prediction */
        int sum = 0;
    };

    /** A page-crossing lookahead step, to start the history of the page
     * it enters */
    struct HistoryEntry
    {
        bool valid = false;
        signature_t signature = 0;
        unsigned confidence = 0;
        /** Block offset predicted in the new page */
        unsigned offset = 0;
        stride_t delta = 0;
    };

    /** Sums at or above this issue the prefetch into this cache */
    const int thresholdHigh;
    /** Sums below this drop the candidate */
    const int thresholdLow;
    /** Correct predictions with a sum at or above this are not trained */
    const int trainingThresholdPositive;
    /** Correct predictions with a sum at or below this are not trained */
    const int trainingThresholdNegative;
    const int weightMax;
    const int weightMin;

    const unsigned prefetchTableIndexBits;
    const unsigned prefetchTableTagBits;
    const unsigned rejectTableIndexBits;
    const unsigned rejectTableTagBits;

    /** Prefetches allowed per access, shared out among recent pages */
    const unsigned issueBudget;
    /** Most candidates one access may produce over all depths */
    const unsigned maxCandidates;
    /** Bits of the global accuracy counters; both halve past this */
    const unsigned accuracyCounterBits;

    /** Entries of each feature's weight table */
    static const std::array<unsigned, NumFeatures> weightTableEntries;
    std::array<std::vector<int8_t>, NumFeatures> weights;

    std::vector<FilterEntry> prefetchTable;
    std::vector<FilterEntry> rejectTable;
    std::vector<HistoryEntry> historyRegister;

    /** Pages of the most recent accesses, most recent first */
    std::vector<Addr> recentPages;
    /** PCs of the most recent accesses, most recent first */
    std::array<Addr, 3> pcHistory{};

    /** Prefetches issued into this cache and demanded, for the global
     * accuracy that scales lookahead confidence */
    uint64_t accuracyIssued = 0;
    uint64_t accuracyUseful = 0;

    /** Set when the last signature table miss started from the
     * history register */
    bool seededFromHistory = false;

    static uint64_t hash(uint64_t key);
    void tableSlot(Addr addr, unsigned index_bits, unsigned tag_bits,
                   size_t &index, uint64_t &tag) const;

    std::array<size_t, NumFeatures> featureIndices(const Features &f) const;
    int predict(const Features &f) const;
    /** Train a recorded prediction; correct says whether it was right */
    void train(const FilterEntry &entry, bool correct);

    /** The block is in the Prefetch Table, prefetched or demanded */
    bool inPrefetchTable(Addr addr) const;
    void recordPrefetch(Addr addr, const Features &f, int sum);
    void recordReject(Addr addr, const Features &f, int sum);
    void observeDemand(Addr addr);

    void updateHistory(signature_t signature, unsigned confidence,
                       unsigned offset, stride_t delta);

    void handleSignatureTableMiss(stride_t current_block,
                                  signature_t &new_signature, double &new_conf,
                                  stride_t &new_stride) override;

    struct PPFStats : public statistics::Group
    {
        PPFStats(statistics::Group *parent);

        statistics::Scalar candidates;
        statistics::Scalar acceptedHigh;
        statistics::Scalar acceptedLow;
        statistics::Scalar rejected;
        statistics::Scalar issued;
        statistics::Scalar issuedNextLevel;
        statistics::Scalar redundant;
        statistics::Scalar overBudget;
        statistics::Scalar pageCrossings;
        statistics::Scalar historySeeds;
        statistics::Scalar trainedUseful;
        statistics::Scalar trainedUseless;
        statistics::Scalar trainedRejected;
        statistics::Histogram lookaheadDepth;
    } ppfStats;

  public:
    SignaturePathPPF(const SignaturePathPPFPrefetcherParams &p);

    void calculatePrefetch(const PrefetchInfo &pfi,
                           std::vector<AddrPriority> &addresses,
                           const CacheAccessor &cache) override;

    void
    calculatePrefetchByLevel(const PrefetchInfo &pfi,
                             std::vector<AddrPriority> &addresses,
                             std::vector<AddrPriority> &next_level_addresses,
                             const CacheAccessor &cache) override;

    void notifyEvict(const CacheDataUpdateProbeArg &info) override;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_SIGNATURE_PATH_PPF_HH__
