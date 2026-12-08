#include "mem/cache/prefetch/signature_path_ppf.hh"

#include <algorithm>

#include "base/logging.hh"
#include "debug/HWPrefetch.hh"
#include "params/SignaturePathPPFPrefetcher.hh"

namespace gem5
{

namespace prefetch
{

// Weight table entries per feature, as in the authors' code; the more
// useful features have the larger tables. The order is that of
// featureIndices().
const std::array<unsigned, SignaturePathPPF::NumFeatures>
    SignaturePathPPF::weightTableEntries = {
        2048, // trigger byte address
        4096, // trigger block address
        4096, // trigger page
        4096, // confidence XOR trigger page
        1024, // signature XOR delta
        4096, // previous three PCs
        1024, // PC XOR depth
        2048, // PC XOR delta
        128,  // confidence
};

SignaturePathPPF::SignaturePathPPF(const SignaturePathPPFPrefetcherParams &p)
    : SignaturePathV2(p),
      thresholdHigh(p.perceptron_threshold_high),
      thresholdLow(p.perceptron_threshold_low),
      trainingThresholdPositive(p.training_threshold_positive),
      trainingThresholdNegative(p.training_threshold_negative),
      weightMax((1 << (p.weight_bits - 1)) - 1),
      weightMin(-(1 << (p.weight_bits - 1))),
      prefetchTableIndexBits(p.prefetch_table_index_bits),
      prefetchTableTagBits(p.prefetch_table_tag_bits),
      rejectTableIndexBits(p.reject_table_index_bits),
      rejectTableTagBits(p.reject_table_tag_bits),
      issueBudget(p.issue_budget),
      maxCandidates(p.max_candidates),
      accuracyCounterBits(p.accuracy_counter_bits),
      prefetchTable(1ULL << p.prefetch_table_index_bits),
      rejectTable(1ULL << p.reject_table_index_bits),
      historyRegister(p.global_history_register_entries),
      recentPages(p.recent_pages, 0),
      ppfStats(this)
{
    fatal_if(thresholdLow > thresholdHigh,
             "perceptron_threshold_low must not exceed "
             "perceptron_threshold_high");
    fatal_if(p.weight_bits < 2 || p.weight_bits > 8,
             "weight_bits must be between 2 and 8");
    fatal_if(p.recent_pages == 0, "recent_pages must be at least 1");
    for (unsigned i = 0; i < NumFeatures; i++) {
        weights[i].assign(weightTableEntries[i], 0);
    }
}

uint64_t
SignaturePathPPF::hash(uint64_t key)
{
    // Robert Jenkins' 32-bit mix, then Knuth's multiplicative method, as
    // in the authors' code.
    key += (key << 12);
    key ^= (key >> 22);
    key += (key << 4);
    key ^= (key >> 9);
    key += (key << 10);
    key ^= (key >> 2);
    key += (key << 7);
    key ^= (key >> 12);
    return (key >> 3) * 2654435761ULL;
}

void
SignaturePathPPF::tableSlot(Addr addr, unsigned index_bits, unsigned tag_bits,
                            size_t &index, uint64_t &tag) const
{
    const uint64_t h = hash(addr >> lBlkSize);
    index = (h >> tag_bits) & mask(index_bits);
    tag = h & mask(tag_bits);
}

std::array<size_t, SignaturePathPPF::NumFeatures>
SignaturePathPPF::featureIndices(const Features &f) const
{
    const uint64_t block = f.triggerAddr >> lBlkSize;
    const uint64_t page = f.triggerAddr / pageBytes;
    // The delta in the 7-bit sign-magnitude form of the authors' code
    const uint64_t delta = f.delta < 0 ? -f.delta + (1 << 6) : f.delta;
    const uint64_t pcs =
        f.pcHistory[0] ^ (f.pcHistory[1] >> 1) ^ (f.pcHistory[2] >> 2);

    const std::array<uint64_t, NumFeatures> keys = {
        f.triggerAddr,       block, page,           f.confidence ^ page,
        f.signature ^ delta, pcs,   f.pc ^ f.depth, f.pc ^ delta,
        f.confidence,
    };
    std::array<size_t, NumFeatures> indices;
    for (unsigned i = 0; i < NumFeatures; i++) {
        indices[i] = keys[i] % weightTableEntries[i];
    }
    return indices;
}

int
SignaturePathPPF::predict(const Features &f) const
{
    const auto indices = featureIndices(f);
    int sum = 0;
    for (unsigned i = 0; i < NumFeatures; i++) {
        sum += weights[i][indices[i]];
    }
    return sum;
}

void
SignaturePathPPF::train(const FilterEntry &entry, bool correct)
{
    const bool issued = entry.sum >= thresholdHigh;
    int step;
    if (!correct) {
        step = issued ? -1 : 1;
    } else if (entry.sum > trainingThresholdNegative &&
               entry.sum < trainingThresholdPositive) {
        step = issued ? 1 : -1;
    } else {
        return;
    }
    const auto indices = featureIndices(entry.features);
    for (unsigned i = 0; i < NumFeatures; i++) {
        int8_t &w = weights[i][indices[i]];
        w = std::clamp(w + step, weightMin, weightMax);
    }
}

bool
SignaturePathPPF::inPrefetchTable(Addr addr) const
{
    size_t index;
    uint64_t tag;
    tableSlot(addr, prefetchTableIndexBits, prefetchTableTagBits, index, tag);
    const FilterEntry &e = prefetchTable[index];
    return (e.valid || e.useful) && e.tag == tag;
}

void
SignaturePathPPF::recordPrefetch(Addr addr, const Features &f, int sum)
{
    size_t index;
    uint64_t tag;
    tableSlot(addr, prefetchTableIndexBits, prefetchTableTagBits, index, tag);
    FilterEntry &e = prefetchTable[index];
    e.valid = true;
    e.useful = false;
    e.tag = tag;
    e.features = f;
    e.sum = sum;
}

void
SignaturePathPPF::recordReject(Addr addr, const Features &f, int sum)
{
    if (inPrefetchTable(addr)) {
        return;
    }
    size_t index;
    uint64_t tag;
    tableSlot(addr, rejectTableIndexBits, rejectTableTagBits, index, tag);
    FilterEntry &e = rejectTable[index];
    e.valid = true;
    e.tag = tag;
    e.features = f;
    e.sum = sum;
}

void
SignaturePathPPF::observeDemand(Addr addr)
{
    size_t index;
    uint64_t tag;
    tableSlot(addr, prefetchTableIndexBits, prefetchTableTagBits, index, tag);
    FilterEntry &e = prefetchTable[index];
    if (e.tag == tag && !e.useful) {
        e.useful = true;
        if (e.valid) {
            accuracyUseful++;
            train(e, true);
            ppfStats.trainedUseful++;
        }
    }
    if (!(e.valid && e.tag == tag)) {
        size_t rindex;
        uint64_t rtag;
        tableSlot(addr, rejectTableIndexBits, rejectTableTagBits, rindex,
                  rtag);
        FilterEntry &r = rejectTable[rindex];
        if (r.valid && r.tag == rtag) {
            train(r, false);
            ppfStats.trainedRejected++;
            r.valid = false;
            r.tag = 0;
        }
    }
}

void
SignaturePathPPF::notifyEvict(const CacheDataUpdateProbeArg &info)
{
    // Only lines this cache held: a next-level prefetch passes through
    // without allocating, and its departure is not an eviction.
    if (!info.accessor.inCache(info.addr, info.isSecure)) {
        return;
    }
    // As in the authors' code, the slots of the evicted block are
    // cleared without comparing tags.
    size_t index;
    uint64_t tag;
    tableSlot(info.addr, prefetchTableIndexBits, prefetchTableTagBits, index,
              tag);
    FilterEntry &e = prefetchTable[index];
    if (e.valid && !e.useful) {
        if (accuracyUseful > 0) {
            accuracyUseful--;
        }
        train(e, false);
        ppfStats.trainedUseless++;
    }
    e.valid = false;
    e.useful = false;
    e.tag = 0;

    tableSlot(info.addr, rejectTableIndexBits, rejectTableTagBits, index, tag);
    rejectTable[index].valid = false;
    rejectTable[index].tag = 0;
}

void
SignaturePathPPF::updateHistory(signature_t signature, unsigned confidence,
                                unsigned offset, stride_t delta)
{
    // An entry for the same offset is refreshed; otherwise the least
    // confident entry is replaced.
    HistoryEntry *victim = &historyRegister.front();
    for (auto &h : historyRegister) {
        if (h.valid && h.offset == offset) {
            h.signature = signature;
            h.confidence = confidence;
            h.delta = delta;
            return;
        }
        if (h.confidence < victim->confidence) {
            victim = &h;
        }
    }
    victim->valid = true;
    victim->signature = signature;
    victim->confidence = confidence;
    victim->offset = offset;
    victim->delta = delta;
}

void
SignaturePathPPF::handleSignatureTableMiss(stride_t current_block,
                                           signature_t &new_signature,
                                           double &new_conf,
                                           stride_t &new_stride)
{
    const HistoryEntry *best = nullptr;
    for (const auto &h : historyRegister) {
        if (h.valid && h.offset == current_block &&
            h.confidence > (best ? best->confidence : 0)) {
            best = &h;
        }
    }
    seededFromHistory = best != nullptr;
    if (best) {
        new_signature = updateSignature(best->signature, best->delta);
        new_conf = best->confidence / 100.0;
        new_stride = best->delta;
    } else {
        new_signature = current_block;
        new_conf = 1.0;
        new_stride = current_block;
    }
}

void
SignaturePathPPF::calculatePrefetch(const PrefetchInfo &pfi,
                                    std::vector<AddrPriority> &addresses,
                                    const CacheAccessor &cache)
{
    std::vector<AddrPriority> next_level_addresses;
    calculatePrefetchByLevel(pfi, addresses, next_level_addresses, cache);
}

void
SignaturePathPPF::calculatePrefetchByLevel(
    const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses,
    std::vector<AddrPriority> &next_level_addresses,
    const CacheAccessor &cache)
{
    const Addr addr = pfi.getAddr();
    const Addr ppn = addr / pageBytes;
    const Addr page_addr = ppn * pageBytes;
    const stride_t blocks_per_page = pageBytes / blkSize;
    const stride_t block = (addr % pageBytes) / blkSize;

    // The features see the PCs of the three accesses before this one.
    const std::array<Addr, 3> history = pcHistory;
    pcHistory = {pfi.hasPC() ? pfi.getPC() : 0, pcHistory[0], pcHistory[1]};
    const Addr pc = pcHistory[0];

    // The issue budget is shared among the distinct recent pages.
    std::rotate(recentPages.rbegin(), recentPages.rbegin() + 1,
                recentPages.rend());
    recentPages.front() = ppn;
    unsigned distinct_pages = 0;
    for (size_t i = 0; i < recentPages.size(); i++) {
        if (std::find(recentPages.begin(), recentPages.begin() + i,
                      recentPages[i]) == recentPages.begin() + i) {
            distinct_pages++;
        }
    }
    const unsigned budget = issueBudget / distinct_pages;

    const unsigned accuracy =
        accuracyIssued ? 100 * accuracyUseful / accuracyIssued : 0;

    observeDemand(addr);

    bool miss;
    stride_t stride;
    double initial_confidence;
    seededFromHistory = false;
    SignatureEntry &entry = getSignatureEntry(ppn, pfi.isSecure(), block, miss,
                                              stride, initial_confidence);
    if (miss) {
        // A new page is predicted from only if a crossing lookahead
        // predicted its first block.
        if (!seededFromHistory) {
            return;
        }
        ppfStats.historySeeds++;
    } else {
        if (stride == 0) {
            return;
        }
        updatePatternTable(entry.signature, stride);
        entry.signature = updateSignature(entry.signature, stride);
    }

    struct Candidate
    {
        stride_t target;
        stride_t stride;
        Features features;
        int sum;
    };
    std::vector<Candidate> accepted;

    signature_t signature = entry.signature;
    // Block the lookahead stands on; it may leave the page.
    stride_t position = block;
    unsigned depth = 0;
    unsigned path_confidence = 100;
    unsigned num_candidates = 0;
    unsigned num_issued = 0;

    while (true) {
        PatternEntry *pattern = patternTable.findEntry({signature, false});
        if (pattern == nullptr || pattern->counter == 0) {
            break;
        }

        accepted.clear();
        const PatternStrideEntry *next = nullptr;
        unsigned max_confidence = 0;
        for (const auto &s : pattern->strideEntries) {
            const unsigned c_delta = s.counter;
            const unsigned c_sig = pattern->counter;
            const unsigned confidence =
                depth == 0
                    ? 100 * c_delta / c_sig
                    : accuracy * c_delta / c_sig * path_confidence / 100;
            if (confidence == 0) {
                continue;
            }
            ppfStats.candidates++;

            const stride_t target = position + s.stride;
            const bool in_page = target >= 0 && target < blocks_per_page;
            Features f;
            f.triggerAddr = addr;
            f.pc = pc;
            f.pcHistory = history;
            f.delta = target - block;
            f.signature = signature;
            f.confidence = confidence;
            f.depth = depth;
            const int sum = predict(f);

            if (sum < thresholdLow) {
                ppfStats.rejected++;
            } else if (num_candidates < maxCandidates) {
                num_candidates++;
                accepted.push_back({target, s.stride, f, sum});
                if (sum >= thresholdHigh) {
                    ppfStats.acceptedHigh++;
                } else {
                    ppfStats.acceptedLow++;
                }
                if (confidence > max_confidence) {
                    max_confidence = confidence;
                    next = &s;
                }
            }
            // Not prefetched into this cache: watch for a demand that
            // proves it wrong.
            if (sum < thresholdHigh && in_page) {
                recordReject(page_addr + target * blkSize, f, sum);
            }
        }

        for (const auto &c : accepted) {
            if (c.target < 0 || c.target >= blocks_per_page) {
                // Keep the step, to start the history of the next page.
                ppfStats.pageCrossings++;
                const unsigned offset =
                    ((c.target % blocks_per_page) + blocks_per_page) %
                    blocks_per_page;
                updateHistory(signature, c.features.confidence, offset,
                              c.stride);
                continue;
            }
            const bool this_level = c.sum >= thresholdHigh;
            if (!this_level && !nextLevelFills) {
                continue;
            }
            if (num_issued >= budget) {
                ppfStats.overBudget++;
                continue;
            }
            const Addr pf_addr = page_addr + c.target * blkSize;
            if (inPrefetchTable(pf_addr)) {
                ppfStats.redundant++;
                continue;
            }
            num_issued++;
            if (!this_level) {
                // As in the authors' code, a next-level prefetch is not
                // recorded: the filter learns from this cache only.
                next_level_addresses.push_back(AddrPriority(pf_addr, 0));
                ppfStats.issuedNextLevel++;
                continue;
            }
            recordPrefetch(pf_addr, c.features, c.sum);
            DPRINTF(HWPrefetch, "PPF: prefetch %#x depth %u conf %u sum %d\n",
                    pf_addr, depth, c.features.confidence, c.sum);
            addresses.push_back(AddrPriority(pf_addr, 0));
            ppfStats.issued++;
            if (++accuracyIssued > mask(accuracyCounterBits)) {
                accuracyIssued >>= 1;
                accuracyUseful >>= 1;
            }
        }

        if (next == nullptr) {
            break;
        }
        depth++;
        path_confidence = max_confidence;
        position += next->stride;
        signature = updateSignature(signature, next->stride);
    }
    ppfStats.lookaheadDepth.sample(depth);
}

SignaturePathPPF::PPFStats::PPFStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(candidates, statistics::units::Count::get(),
               "pattern table candidates with a non-zero confidence"),
      ADD_STAT(acceptedHigh, statistics::units::Count::get(),
               "candidates with a perceptron sum at or above the high "
               "threshold (prefetch into this cache)"),
      ADD_STAT(acceptedLow, statistics::units::Count::get(),
               "candidates between the low and the high threshold (fill of "
               "the next level; they also lead the lookahead)"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "candidates below the low threshold"),
      ADD_STAT(issued, statistics::units::Count::get(),
               "prefetches into this cache sent to the queue"),
      ADD_STAT(issuedNextLevel, statistics::units::Count::get(),
               "prefetches into the next level sent to the queue"),
      ADD_STAT(redundant, statistics::units::Count::get(),
               "prefetches not sent because their block is in the Prefetch "
               "Table"),
      ADD_STAT(overBudget, statistics::units::Count::get(),
               "prefetches not sent because the access used its budget"),
      ADD_STAT(pageCrossings, statistics::units::Count::get(),
               "accepted candidates outside the page, kept in the global "
               "history register"),
      ADD_STAT(historySeeds, statistics::units::Count::get(),
               "new pages whose signature came from the global history "
               "register"),
      ADD_STAT(trainedUseful, statistics::units::Count::get(),
               "demands for a recorded prefetch (trained up unless already "
               "confident)"),
      ADD_STAT(trainedUseless, statistics::units::Count::get(),
               "evictions of a recorded prefetch never demanded (trained "
               "down)"),
      ADD_STAT(trainedRejected, statistics::units::Count::get(),
               "demands for a refused candidate (trained up)"),
      ADD_STAT(lookaheadDepth, statistics::units::Count::get(),
               "lookahead depth reached per access")
{
    lookaheadDepth.init(16);
}

} // namespace prefetch
} // namespace gem5
