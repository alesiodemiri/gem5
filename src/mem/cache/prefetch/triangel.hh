/*
 * Copyright (c) 2023
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2005 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/**
 * @file
 * Triangel, a temporal prefetcher. Reference:
 *   Ainsworth, S., Mukhanov, L. (2024). Triangel: A High-Performance,
 *   Accurate, Timely On-Chip Temporal Prefetcher. ISCA-51.
 *
 * For each load PC it learns which block follows which, stores the pairs
 * (block, next block) in a history table, and prefetches along them. The
 * table is large (1 MiB by default), so it is not trusted blindly:
 *  - a history sampler and a second-chance sampler rate, per PC, how often
 *    a pair is reused before it would leave the table (reuse confidence)
 *    and how often the same successor follows (pattern confidence, and a
 *    stricter high pattern confidence). Only PCs confident on both store
 *    pairs and prefetch;
 *  - lookahead: a PC with a very regular pattern stores the pair (block
 *    before last, block), and with high pattern confidence prefetches up
 *    to degree blocks deep along the table;
 *  - a metadata reuse buffer keeps the table entries read recently, so
 *    that a chain read again is not read from the table again.
 *
 * Ported from the gem5 code of the Triangel artifact
 * (github.com/SamAinsworth/gem5-triangel, commit bd4a8fe), with its
 * default configuration. Options off by default there (Hawkeye sets, a
 * Bloom filter for sizing, address compression, sample confidence, small
 * duellers) are not ported.
 *
 * Differences from that code:
 *  - The table has a fixed size (history_entries). In the artifact it
 *    takes ways of the last-level cache, and set duellers resize it every
 *    500K trainings, starting from empty. Here it is held by the
 *    prefetcher at its largest size from the start, and no cache capacity
 *    is taken for it.
 *  - Each table read in a prefetch chain costs metadata_latency cycles:
 *    a prefetch waits for the reads before it in its chain (issueDelay)
 *    and has that delay as its queue priority, as in the artifact.
 *  - The second-chance sampler places an entry in the set of the block it
 *    is tagged with. The artifact chose the set by the block just
 *    accessed, so a later lookup found the entry only when both blocks
 *    shared a set; second_chance_set_by_access does as the artifact.
 */

#ifndef __MEM_CACHE_PREFETCH_TRIANGEL_HH__
#define __MEM_CACHE_PREFETCH_TRIANGEL_HH__

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "base/cache/associative_cache.hh"
#include "base/random.hh"
#include "base/sat_counter.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/cache/tags/tagged_entry.hh"
#include "params/TriangelHistoryIndexing.hh"

namespace gem5
{

struct TriangelPrefetcherParams;

namespace prefetch
{

/**
 * Indexing of the history table, as in the artifact. The key is a block
 * index. Its tag is a 10-bit fold of the block index above the group
 * index; its set is the block index times the group's number of ways
 * plus the tag modulo that number, so that the entries of a group spread
 * over all its ways (in the artifact, the ways of the last-level cache
 * the table had taken).
 */
class TriangelHistoryIndexing : public TaggedSetAssociative
{
  public:
    PARAMS(TriangelHistoryIndexing);
    TriangelHistoryIndexing(const Params &p);

    uint32_t extractSet(const KeyType &key) const override;
    Addr extractTag(const Addr addr) const override;

    /** Set the number of ways of a group of table sets; done once */
    void setWays(unsigned ways);

  protected:
    unsigned ways = 1;
};

/** A history table entry: the block that followed a block */
struct TriangelHistoryEntry : public TaggedEntry
{
    /** The block index that followed */
    Addr address = 0;
    /** The last update repeated the stored successor */
    bool confident = false;
    /** When the entry was read into the reuse buffer */
    Cycles readCycle = Cycles(0);

    TriangelHistoryEntry(TagExtractor ext) { registerTagExtractor(ext); }

    void
    invalidate() override
    {
        TaggedEntry::invalidate();
        address = 0;
        confident = false;
        readCycle = Cycles(0);
    }
};

/**
 * The history table. A set is a cache line, which holds fewer entries
 * (history_line_entries) than its power-of-two associativity: only the
 * first entries of a set are filled.
 */
class TriangelHistoryTable : public AssociativeCache<TriangelHistoryEntry>
{
  public:
    TriangelHistoryTable(const std::string &name, size_t entries, size_t assoc,
                         size_t line_entries,
                         BaseReplacementPolicy *repl_policy,
                         TriangelHistoryIndexing *indexing_policy);

    TriangelHistoryEntry *findVictim(const KeyType &key) override;

  private:
    const size_t lineEntries;
};

class Triangel : public Queued
{
  protected:
    /** Cycles to read the history table, per read of a prefetch chain */
    const Cycles metadataLatency;
    /** Entries the history table holds */
    const unsigned historyEntries;
    /** Most blocks prefetched per access with high pattern confidence */
    const unsigned degree;
    const bool shouldLookahead;
    const bool useSecondChance;
    const bool secondChanceSetByAccess;
    const bool useReuse;
    const bool usePattern;
    const bool useHighPattern;
    const bool useReuseBuffer;
    /** Favour performance over metadata traffic: milder pattern
     * penalties */
    const bool perfBias;
    /** Let a second-chance entry count only within 512 accesses */
    const bool timedSecondChance;

    /** Chance, in billionths, that a PC is sampled: sampler entries over
     * table entries */
    const uint64_t sampleChance;

    Random::RandomPtr rng;

    SatCounter8 globalReuseConfidence;
    SatCounter8 globalPatternConfidence;
    SatCounter8 globalHighPatternConfidence;

    /** Accesses, to time second-chance entries */
    uint64_t secondChanceTimestamp = 0;

    TriangelHistoryTable historyTable;

    /** Per PC, the blocks it last missed on and its confidences */
    struct TrainingUnitEntry : public TaggedEntry
    {
        Addr lastAddress = 0;
        Addr lastLastAddress = 0;
        /** Trainings of this PC; kept across replacement, so that the
         * sampler's distances stay meaningful */
        int64_t localTimestamp = 0;
        SatCounter8 reuseConfidence;
        SatCounter8 patternConfidence;
        SatCounter8 highPatternConfidence;
        SatCounter8 replaceRate;
        /** Store pairs two blocks apart (lookahead) */
        bool lookaheadTwo = false;

        TrainingUnitEntry(TagExtractor ext)
            : reuseConfidence(4, 8),
              patternConfidence(4, 8),
              highPatternConfidence(4, 8),
              replaceRate(4, 8)
        {
            registerTagExtractor(ext);
        }

        void
        invalidate() override
        {
            TaggedEntry::invalidate();
            lastAddress = 0;
            lastLastAddress = 0;
            reuseConfidence.reset();
            patternConfidence.reset();
            highPatternConfidence.reset();
            replaceRate.reset();
            lookaheadTwo = false;
        }
    };
    AssociativeCache<TrainingUnitEntry> trainingUnit;

    /** A sampled pair, tagged by its first block */
    struct SampleEntry : public TaggedEntry
    {
        TrainingUnitEntry *entry = nullptr;
        bool reused = false;
        int64_t localTimestamp = 0;
        Addr next = 0;
        bool confident = false;

        SampleEntry(TagExtractor ext) { registerTagExtractor(ext); }

        void
        clear()
        {
            entry = nullptr;
            reused = false;
            localTimestamp = 0;
            next = 0;
            confident = false;
        }
    };
    AssociativeCache<SampleEntry> historySampler;

    /** A successor that did not come when expected, tagged by that
     * successor: if it comes soon after, the PC's pattern holds */
    struct SecondChanceEntry : public TaggedEntry
    {
        Addr pc = 0;
        uint64_t timestamp = 0;
        bool used = false;

        SecondChanceEntry(TagExtractor ext) { registerTagExtractor(ext); }
    };
    AssociativeCache<SecondChanceEntry> secondChanceUnit;

    AssociativeCache<TriangelHistoryEntry> reuseBuffer;
    /** The last read of the table was served by the reuse buffer */
    bool lastReadFromReuseBuffer = false;

    /** Delays of the prefetches made by the current access */
    std::unordered_map<Addr, Cycles> pendingDelays;

    bool randomChance(int reuse_conf, int replace_rate);

    TriangelHistoryEntry *getHistoryEntry(Addr index, bool is_secure, bool add,
                                          bool readonly);

    /** Lower a PC's pattern confidences after a broken pattern */
    void penalisePattern(TrainingUnitEntry *entry);

    /** Prefetch a block once delay cycles have passed */
    void addPrefetch(std::vector<AddrPriority> &addresses, Addr block_index,
                     Cycles delay);

    Cycles issueDelay(Addr pf_addr) const override;

    struct TriangelStats : public statistics::Group
    {
        TriangelStats(statistics::Group *parent);

        statistics::Scalar trainings;
        statistics::Scalar confidentTrainings;
        statistics::Scalar historyHits;
        statistics::Scalar historyMisses;
        statistics::Scalar reuseBufferHits;
        statistics::Scalar notReissued;
        statistics::Scalar secondChanceHits;
        statistics::Scalar metadataAccesses;
    } triangelStats;

  public:
    Triangel(const TriangelPrefetcherParams &p);

    void calculatePrefetch(const PrefetchInfo &pfi,
                           std::vector<AddrPriority> &addresses,
                           const CacheAccessor &cache) override;
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_TRIANGEL_HH__
