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

#include "mem/cache/prefetch/triangel.hh"

#include "base/bitfield.hh"
#include "base/intmath.hh"
#include "base/logging.hh"
#include "debug/HWPrefetch.hh"
#include "params/TriangelPrefetcher.hh"

namespace gem5
{

namespace prefetch
{

TriangelHistoryIndexing::TriangelHistoryIndexing(const Params &p)
    : TaggedSetAssociative(p)
{}

void
TriangelHistoryIndexing::setWays(unsigned new_ways)
{
    fatal_if(new_ways == 0 || numSets % new_ways != 0 ||
                 !isPowerOf2(numSets / new_ways),
             "The history table's %u sets must divide into a power-of-two "
             "number of groups of %u",
             numSets, new_ways);
    ways = new_ways;
}

uint32_t
TriangelHistoryIndexing::extractSet(const KeyType &key) const
{
    const Addr addr = key.address;
    return ((addr * ways) + (extractTag(addr) % ways)) & setMask;
}

Addr
TriangelHistoryIndexing::extractTag(const Addr addr) const
{
    // A 10-bit fold of the block index above the group index, as in the
    // artifact (the tag of the Triangel paper).
    constexpr unsigned width = 10;
    Addr rest = addr / (numSets / ways);
    Addr tag = 0;
    for (unsigned bit = 0; bit < 64; bit += width) {
        tag ^= rest & mask(width);
        rest >>= width;
    }
    return tag;
}

TriangelHistoryTable::TriangelHistoryTable(
    const std::string &name, size_t entries, size_t assoc, size_t line_entries,
    BaseReplacementPolicy *repl_policy,
    TriangelHistoryIndexing *indexing_policy)
    : AssociativeCache<TriangelHistoryEntry>(
          name, entries, assoc, repl_policy, indexing_policy,
          TriangelHistoryEntry(genTagExtractor(indexing_policy))),
      lineEntries(line_entries)
{
    fatal_if(line_entries == 0 || line_entries > assoc,
             "A history line holds between 1 and %u entries", assoc);
}

TriangelHistoryEntry *
TriangelHistoryTable::findVictim(const KeyType &key)
{
    auto candidates = indexingPolicy->getPossibleEntries(key);
    candidates.resize(lineEntries);
    auto victim =
        static_cast<TriangelHistoryEntry *>(replPolicy->getVictim(candidates));
    invalidate(victim);
    return victim;
}

namespace
{

TriangelHistoryIndexing *
historyIndexing(TaggedIndexingPolicy *policy)
{
    auto *indexing = dynamic_cast<TriangelHistoryIndexing *>(policy);
    fatal_if(!indexing, "history_indexing_policy must be a "
                        "TriangelHistoryIndexing");
    return indexing;
}

} // anonymous namespace

Triangel::Triangel(const TriangelPrefetcherParams &p)
    : Queued(p),
      metadataLatency(p.metadata_latency),
      historyEntries(p.history_entries),
      degree(p.degree),
      shouldLookahead(p.should_lookahead),
      useSecondChance(p.use_second_chance),
      secondChanceSetByAccess(p.second_chance_set_by_access),
      useReuse(p.use_reuse),
      usePattern(p.use_pattern),
      useHighPattern(p.use_high_pattern),
      useReuseBuffer(p.use_reuse_buffer),
      perfBias(p.perf_bias),
      timedSecondChance(p.timed_second_chance),
      sampleChance(1000000000ULL * p.sample_entries / p.history_table_entries),
      rng(Random::genRandom()),
      globalReuseConfidence(7, 64),
      globalPatternConfidence(7, 64),
      globalHighPatternConfidence(7, 64),
      historyTable(name() + ".historyTable", p.history_table_entries,
                   p.history_table_assoc, p.history_line_entries,
                   p.history_replacement_policy,
                   historyIndexing(p.history_indexing_policy)),
      trainingUnit(
          name() + ".trainingUnit", p.training_unit_entries,
          p.training_unit_assoc, p.training_unit_replacement_policy,
          p.training_unit_indexing_policy,
          TrainingUnitEntry(genTagExtractor(p.training_unit_indexing_policy))),
      historySampler(name() + ".historySampler", p.sample_entries,
                     p.sample_assoc, p.sample_replacement_policy,
                     p.sample_indexing_policy,
                     SampleEntry(genTagExtractor(p.sample_indexing_policy))),
      secondChanceUnit(
          name() + ".secondChanceUnit", p.second_chance_entries,
          p.second_chance_assoc, p.second_chance_replacement_policy,
          p.second_chance_indexing_policy,
          SecondChanceEntry(genTagExtractor(p.second_chance_indexing_policy))),
      reuseBuffer(name() + ".reuseBuffer", p.reuse_buffer_entries,
                  p.reuse_buffer_assoc, p.reuse_buffer_replacement_policy,
                  p.reuse_buffer_indexing_policy,
                  TriangelHistoryEntry(
                      genTagExtractor(p.reuse_buffer_indexing_policy))),
      triangelStats(this)
{
    fatal_if(!crossPages, "Triangel prefetches physical addresses learnt "
                          "from earlier misses: it needs cross_pages");
    fatal_if(p.history_entries % (p.history_ways * p.history_line_entries) !=
                 0,
             "history_entries must fill history_ways ways of whole lines");
    fatal_if(p.history_table_entries / p.history_table_assoc !=
                 p.history_entries / p.history_line_entries,
             "history_table_entries / history_table_assoc must equal "
             "history_entries / history_line_entries: one set per line");
    historyIndexing(p.history_indexing_policy)->setWays(p.history_ways);
}

bool
Triangel::randomChance(int reuse_conf, int replace_rate)
{
    replace_rate -= 8;
    uint64_t base_chance = sampleChance;
    base_chance = replace_rate > 0 ? (base_chance << replace_rate)
                                   : (base_chance >> (-replace_rate));
    base_chance = reuse_conf < 3 ? base_chance / 16 : base_chance;
    const uint64_t chance = rng->random<uint64_t>(0, 1000000000ULL);
    return base_chance >= chance;
}

void
Triangel::penalisePattern(TrainingUnitEntry *entry)
{
    entry->patternConfidence--;
    globalPatternConfidence--;
    if (!perfBias) {
        entry->patternConfidence--;
        globalPatternConfidence--;
    }
    for (int x = 0; x < (perfBias ? 2 : 5); x++) {
        entry->highPatternConfidence--;
        globalHighPatternConfidence--;
    }
}

void
Triangel::addPrefetch(std::vector<AddrPriority> &addresses, Addr block_index,
                      Cycles delay)
{
    // As in the artifact, the delay is also the priority: deeper steps of
    // a chain go first in the queue, and a full queue drops the
    // shallowest.
    const Addr addr = block_index << lBlkSize;
    addresses.push_back(AddrPriority(addr, static_cast<int32_t>(delay)));
    pendingDelays[addr] = delay;
}

Cycles
Triangel::issueDelay(Addr pf_addr) const
{
    auto it = pendingDelays.find(pf_addr);
    return it == pendingDelays.end() ? Cycles(0) : it->second;
}

TriangelHistoryEntry *
Triangel::getHistoryEntry(Addr index, bool is_secure, bool add, bool readonly)
{
    const TriangelHistoryEntry::KeyType key{index, is_secure};

    if (readonly) {
        TriangelHistoryEntry *buffered =
            useReuseBuffer ? reuseBuffer.findEntry(key) : nullptr;
        if (buffered != nullptr) {
            lastReadFromReuseBuffer = true;
            triangelStats.reuseBufferHits++;
            return buffered;
        }
        lastReadFromReuseBuffer = false;
    }

    TriangelHistoryEntry *entry = historyTable.findEntry(key);
    if (readonly || !add) {
        triangelStats.metadataAccesses++;
    }
    if (entry != nullptr) {
        historyTable.accessEntry(entry);
    } else {
        if (!add) {
            return nullptr;
        }
        entry = historyTable.findVictim(key);
        historyTable.insertEntry(key, entry);
    }

    if (readonly && useReuseBuffer) {
        TriangelHistoryEntry *buffered = reuseBuffer.findVictim(key);
        reuseBuffer.insertEntry(key, buffered);
        buffered->address = entry->address;
        buffered->confident = entry->confident;
        buffered->readCycle = curCycle();
    }
    return entry;
}

void
Triangel::calculatePrefetch(const PrefetchInfo &pfi,
                            std::vector<AddrPriority> &addresses,
                            const CacheAccessor &cache)
{
    pendingDelays.clear();
    const Addr addr = blockIndex(pfi.getAddr());
    secondChanceTimestamp++;

    // This prefetcher trains on loads with a PC
    if (!pfi.hasPC() || pfi.isWrite()) {
        return;
    }

    const bool is_secure = pfi.isSecure();
    // Shifted by 2, as in the artifact, to help indexing with Arm PCs
    const Addr pc = pfi.getPC() >> 2;

    TrainingUnitEntry *entry = trainingUnit.findEntry({pc, is_secure});
    bool correlated_addr_found = false;
    Addr index = 0;
    Addr target = 0;

    const int upper_history = globalPatternConfidence > 64 ? 7 : 8;
    const int high_upper_history = globalHighPatternConfidence > 64 ? 7 : 8;
    const int super_history = 14;
    const int upper_reuse = globalReuseConfidence > 64 ? 7 : 8;

    bool should_pf = false;
    bool should_sample = false;
    if (entry != nullptr) {
        trainingUnit.accessEntry(entry);
        correlated_addr_found = true;
        index = entry->lastAddress;
        if (addr == entry->lastAddress) {
            // Do not train twice on the same block
            return;
        }
        if (entry->highPatternConfidence >= super_history || !useHighPattern) {
            entry->lookaheadTwo = true;
        }
        if (entry->patternConfidence < upper_history && useHighPattern) {
            entry->lookaheadTwo = false;
        }
        if (entry->lookaheadTwo && shouldLookahead) {
            index = entry->lastLastAddress;
        }
        target = addr;
        should_pf = (entry->reuseConfidence > upper_reuse || !useReuse) &&
                    (entry->patternConfidence > upper_history || !usePattern);
        triangelStats.trainings++;
        if (should_pf) {
            triangelStats.confidentTrainings++;
        }
    }

    // A new PC: always tracked once most PCs are confident, otherwise
    // only sometimes (and then sampled)
    const bool globally_confident =
        (!useReuse || globalReuseConfidence > 64) &&
        (!useHighPattern || globalHighPatternConfidence > 64) &&
        (!usePattern || globalPatternConfidence > 64);
    if (entry == nullptr && (randomChance(8, 8) || globally_confident)) {
        if (!globally_confident) {
            should_sample = true;
        }
        entry = trainingUnit.findVictim({pc, is_secure});
        DPRINTF(HWPrefetch, "Replacing training entry for PC %#x\n", pc);
        trainingUnit.insertEntry({pc, is_secure}, entry);
        if (globalHighPatternConfidence > 96) {
            entry->lookaheadTwo = true;
        }
    }

    if (correlated_addr_found) {
        // A successor given a second chance came now: the pattern holds
        // if it came soon enough
        SecondChanceEntry *tentry =
            secondChanceUnit.findEntry({addr, is_secure});
        if (tentry != nullptr && !tentry->used) {
            tentry->used = true;
            TrainingUnitEntry *pentry =
                trainingUnit.findEntry({tentry->pc, is_secure});
            if ((!timedSecondChance ||
                 tentry->timestamp + 512 > secondChanceTimestamp) &&
                pentry != nullptr) {
                if (tentry->pc == pc) {
                    pentry->patternConfidence++;
                    pentry->highPatternConfidence++;
                    globalPatternConfidence++;
                    globalHighPatternConfidence++;
                    triangelStats.secondChanceHits++;
                }
            } else if (pentry != nullptr) {
                penalisePattern(pentry);
            }
        }

        // Check the sampled pair that starts at this PC's last block
        SampleEntry *sentry =
            historySampler.findEntry({entry->lastAddress, is_secure});
        if (sentry != nullptr && sentry->entry == entry) {
            const int64_t distance =
                sentry->entry->localTimestamp - sentry->localTimestamp;
            if (distance > 0 && distance < historyEntries) {
                entry->reuseConfidence++;
                globalReuseConfidence++;
            } else if (!sentry->reused) {
                entry->reuseConfidence--;
                globalReuseConfidence--;
            }
            sentry->reused = true;
            DPRINTF(HWPrefetch,
                    "Reuse for block %#x, PC %#x, distance "
                    "%d, confidence %d\n",
                    addr, pc, distance, (int)entry->reuseConfidence);

            const Addr next_addr = sentry->next << lBlkSize;
            const bool will_be_confident = addr == sentry->next;
            if (addr == sentry->next) {
                entry->patternConfidence++;
                entry->highPatternConfidence++;
                globalPatternConfidence++;
                globalHighPatternConfidence++;
            } else if (useSecondChance &&
                       cache.inCache(next_addr, is_secure) &&
                       !cache.hasBeenPrefetched(next_addr, is_secure)) {
                // The expected successor is in the cache, brought in by a
                // demand: not evidence against the pattern
            } else if (useSecondChance) {
                // The expected successor did not come: give it a second
                // chance to come soon. The entry is tagged with the
                // successor and normally placed in its set.
                const Addr set_block =
                    secondChanceSetByAccess ? addr : sentry->next;
                SecondChanceEntry *victim =
                    secondChanceUnit.findVictim({set_block, is_secure});
                if (victim->pc != 0 && !victim->used) {
                    TrainingUnitEntry *pentry =
                        trainingUnit.findEntry({victim->pc, is_secure});
                    if (pentry != nullptr) {
                        penalisePattern(pentry);
                    }
                }
                secondChanceUnit.insertEntry({sentry->next, is_secure},
                                             victim);
                victim->pc = pc;
                victim->timestamp = secondChanceTimestamp;
                victim->used = false;
            } else {
                penalisePattern(entry);
            }
            sentry->next = addr;
            sentry->confident = will_be_confident;
        } else if (should_sample ||
                   randomChance(entry->reuseConfidence, entry->replaceRate)) {
            // Sample the pair that starts at this PC's last block
            sentry =
                historySampler.findVictim({entry->lastAddress, is_secure});
            if (sentry->entry != nullptr) {
                TrainingUnitEntry *pentry = sentry->entry;
                const int64_t distance =
                    pentry->localTimestamp - sentry->localTimestamp;
                if (distance > historyEntries) {
                    // Old enough to leave the table: not reused in time
                    trainingUnit.accessEntry(pentry);
                    if (!sentry->reused) {
                        pentry->reuseConfidence--;
                        globalReuseConfidence--;
                    }
                    entry->replaceRate++;
                } else if (distance > 0 && !sentry->reused) {
                    entry->replaceRate--;
                }
            }
            sentry->clear();
            historySampler.insertEntry({entry->lastAddress, is_secure},
                                       sentry);
            sentry->entry = entry;
            sentry->reused = false;
            sentry->localTimestamp = entry->localTimestamp + 1;
            sentry->next = addr;
            sentry->confident = false;
        }
    }

    // Store the pair (index, target)
    if (correlated_addr_found && should_pf) {
        TriangelHistoryEntry *mapping =
            getHistoryEntry(index, is_secure, false, false);
        if (mapping == nullptr) {
            mapping = getHistoryEntry(index, is_secure, true, false);
            mapping->address = target;
            mapping->confident = false;
        }
        const bool confident = mapping->address == target;
        const bool was_confident = mapping->confident;
        mapping->confident = confident;
        if (!was_confident) {
            mapping->address = target;
        }
        if (was_confident && confident && useReuseBuffer &&
            reuseBuffer.findEntry({index, is_secure}) != nullptr) {
            // Nothing to update: no need to write the table
            triangelStats.metadataAccesses--;
        }
    }

    // Prefetch along the table from this block
    if (target != 0 && should_pf) {
        TriangelHistoryEntry *pf_target =
            getHistoryEntry(target, is_secure, false, true);
        if (pf_target == nullptr) {
            triangelStats.historyMisses++;
        }
        const bool high_degree_pf =
            pf_target != nullptr &&
            (entry->highPatternConfidence > high_upper_history ||
             !useHighPattern);
        const unsigned max = high_degree_pf ? degree : 1;
        unsigned deg = 0;
        Cycles delay = metadataLatency;
        while (pf_target != nullptr && deg < max) {
            triangelStats.historyHits++;
            // A step served by the reuse buffer was read recently, and
            // prefetched then: it costs the rest of that read's latency
            // and is not prefetched again.
            Cycles extra_delay = metadataLatency;
            if (lastReadFromReuseBuffer && useReuseBuffer) {
                const Cycles since = curCycle() - pf_target->readCycle;
                extra_delay = since >= metadataLatency ? Cycles(0) : since;
            }
            const Addr lookup = pf_target->address;
            if (extra_delay == metadataLatency) {
                DPRINTF(HWPrefetch,
                        "Prefetching %#x on miss at %#x, "
                        "PC %#x\n",
                        lookup << lBlkSize, addr << lBlkSize, pc);
                addPrefetch(addresses, lookup, delay);
            } else {
                triangelStats.notReissued++;
            }
            delay += extra_delay;
            deg++;
            pf_target = deg < max
                            ? getHistoryEntry(lookup, is_secure, false, true)
                            : nullptr;
        }
    }

    if (entry != nullptr) {
        entry->lastLastAddress = entry->lastAddress;
        entry->lastAddress = addr;
        entry->localTimestamp++;
    }
}

Triangel::TriangelStats::TriangelStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(trainings, statistics::units::Count::get(),
               "accesses by a PC already in the training unit"),
      ADD_STAT(confidentTrainings, statistics::units::Count::get(),
               "trainings by a PC confident enough to store and prefetch"),
      ADD_STAT(historyHits, statistics::units::Count::get(),
               "history reads that found a successor to prefetch"),
      ADD_STAT(historyMisses, statistics::units::Count::get(),
               "confident trainings whose block had no successor in the "
               "history table"),
      ADD_STAT(reuseBufferHits, statistics::units::Count::get(),
               "history reads served by the metadata reuse buffer"),
      ADD_STAT(notReissued, statistics::units::Count::get(),
               "chain steps from the reuse buffer not prefetched again"),
      ADD_STAT(secondChanceHits, statistics::units::Count::get(),
               "successors that came within their second chance"),
      ADD_STAT(metadataAccesses, statistics::units::Count::get(),
               "reads and writes of the history table, counted to estimate "
               "its traffic")
{}

} // namespace prefetch
} // namespace gem5
