/**
 * Copyright (c) 2018 Metempsy Technology Consulting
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

#include "mem/cache/prefetch/irregular_stream_buffer.hh"

#include "debug/HWPrefetch.hh"
#include "params/IrregularStreamBufferPrefetcher.hh"

namespace gem5
{

namespace prefetch
{

IrregularStreamBuffer::IrregularStreamBuffer(
    const IrregularStreamBufferPrefetcherParams &p)
  : Queued(p),
    chunkSize(p.chunk_size),
    prefetchCandidatesPerEntry(p.prefetch_candidates_per_entry),
    degree(p.degree),
    trainingUnit((name() + ".TrainingUnit").c_str(),
        p.training_unit_entries,
        p.training_unit_assoc,
        p.training_unit_replacement_policy,
        p.training_unit_indexing_policy,
        TrainingUnitEntry(genTagExtractor(p.training_unit_indexing_policy))),
    psAddressMappingCache((name() + ".PSAddressMappingCache").c_str(),
        p.address_map_cache_entries,
        p.address_map_cache_assoc,
        p.ps_address_map_cache_replacement_policy,
        p.ps_address_map_cache_indexing_policy,
        AddressMappingEntry(prefetchCandidatesPerEntry,
            p.num_counter_bits,
            genTagExtractor(p.ps_address_map_cache_indexing_policy))),
    spAddressMappingCache((name() + ".SPAddressMappingCache").c_str(),
        p.address_map_cache_entries,
        p.address_map_cache_assoc,
        p.sp_address_map_cache_replacement_policy,
        p.sp_address_map_cache_indexing_policy,
        AddressMappingEntry(prefetchCandidatesPerEntry,
            p.num_counter_bits,
            genTagExtractor(p.sp_address_map_cache_indexing_policy))),
    structuralAddressCounter(0)
{
    fatal_if(!isPowerOf2(prefetchCandidatesPerEntry),
             "ISB prefetch_candidates_per_entry must be a power of 2.");
    fatal_if(p.num_counter_bits == 0,
             "ISB num_counter_bits must be at least 1.");
    fatal_if(chunkSize < 2,
             "ISB chunk_size must be at least 2 to hold a correlated pair.");
}

void
IrregularStreamBuffer::calculatePrefetch(const PrefetchInfo &pfi,
    std::vector<AddrPriority> &addresses,
    const CacheAccessor &cache)
{
    // This prefetcher requires a PC
    if (!pfi.hasPC()) {
        return;
    }
    bool is_secure = pfi.isSecure();
    Addr pc = pfi.getPC();
    Addr addr = blockIndex(pfi.getAddr());

    // Predict FIRST using the existing PS/SP mapping for `addr`, before
    // training updates PS-AMC for `(lastAddress, addr)`. Otherwise, entering
    // a learned stream from a different predecessor reassigns `PS[addr]`
    // before prediction and cascades down the entire stream with zero hits.
    const Addr pred_amc_addr = addr / prefetchCandidatesPerEntry;
    const Addr pred_map_idx = addr % prefetchCandidatesPerEntry;
    AddressMappingEntry *ps_am =
        psAddressMappingCache.findEntry({pred_amc_addr, is_secure});
    if (ps_am != nullptr) {
        psAddressMappingCache.accessEntry(ps_am);
        AddressMapping &mapping = ps_am->mappings[pred_map_idx];
        if (mapping.counter > 0) {
            const Addr offset_in_chunk = mapping.address % chunkSize;
            Addr cached_sp_addr = 0;
            AddressMappingEntry *sp_am = nullptr;
            for (unsigned d = 1; d <= degree; d += 1) {
                if (offset_in_chunk + d >= chunkSize) {
                    break;
                }
                const Addr target_saddr = mapping.address + d;
                const Addr sp_address =
                    target_saddr / prefetchCandidatesPerEntry;
                const Addr sp_index =
                    target_saddr % prefetchCandidatesPerEntry;
                if (sp_am == nullptr || sp_address != cached_sp_addr) {
                    sp_am = spAddressMappingCache.findEntry(
                        {sp_address, is_secure});
                    if (sp_am == nullptr) {
                        break;
                    }
                    spAddressMappingCache.accessEntry(sp_am);
                    cached_sp_addr = sp_address;
                }
                AddressMapping &spm = sp_am->mappings[sp_index];
                if (spm.counter == 0) {
                    break;
                }
                Addr pf_addr = spm.address << lBlkSize;
                addresses.push_back(AddrPriority(pf_addr, 0));
            }
        }
    }

    // Training, if the entry exists, then we found a correlation between
    // the entry lastAddress (named as correlated_addr_A) and the address of
    // the current access (named as correlated_addr_B)
    const TrainingUnitEntry::KeyType key{pc, is_secure};
    TrainingUnitEntry *entry = trainingUnit.findEntry(key);
    bool correlated_addr_found = false;
    Addr correlated_addr_A = 0;
    Addr correlated_addr_B = 0;
    if (entry != nullptr && entry->lastAddressSecure == is_secure) {
        trainingUnit.accessEntry(entry);
        if (entry->lastAddress != addr) {
            correlated_addr_found = true;
            correlated_addr_A = entry->lastAddress;
            correlated_addr_B = addr;
        }
    } else {
        entry = trainingUnit.findVictim(key);
        assert(entry != nullptr);

        trainingUnit.insertEntry(key, entry);
    }
    // Update the entry
    entry->lastAddress = addr;
    entry->lastAddressSecure = is_secure;

    if (correlated_addr_found) {
        // If a correlation was found, update the Physical-to-Structural
        // table accordingly
        // Resolve A first and copy its structural address by value: the
        // getPSMapping() call for B may evict A's PS-AMC line, so no
        // reference to A may be held across it.
        Addr saddr_A;
        {
            AddressMapping &mapping_A =
                getPSMapping(correlated_addr_A, is_secure);
            if (mapping_A.counter == 0) {
                // A is unassigned: allocate a fresh structural chunk for A.
                mapping_A.counter++;
                mapping_A.address = structuralAddressCounter;
                structuralAddressCounter += chunkSize;
                addStructuralToPhysicalEntry(mapping_A.address, is_secure,
                                             correlated_addr_A);
            }
            saddr_A = mapping_A.address;
        }

        const Addr next_saddr = saddr_A + 1;
        const bool same_chunk = (saddr_A % chunkSize) + 1 < chunkSize;

        AddressMapping &mapping_B = getPSMapping(correlated_addr_B, is_secure);
        if (mapping_B.counter > 0 && same_chunk &&
            mapping_B.address == next_saddr) {
            // Existing correlation A -> B confirmed within the same chunk.
            mapping_B.counter++;
        } else if (!same_chunk || !isSPMappingFree(next_saddr, is_secure,
                                                   correlated_addr_B)) {
            // B cannot be placed at next_saddr (chunk boundary, or the slot
            // belongs to another stream). Start a fresh chunk for B only if
            // B is unassigned; existing mappings stay intact so streams do
            // not bounce between chunks or leak SP-AMC lines.
            if (mapping_B.counter == 0) {
                const Addr new_chunk = structuralAddressCounter;
                structuralAddressCounter += chunkSize;
                mapping_B.address = new_chunk;
                mapping_B.counter++;
                addStructuralToPhysicalEntry(new_chunk, is_secure,
                                             correlated_addr_B);
            }
        } else if (mapping_B.counter > 1) {
            // High-confidence mapping for B resists immediate reassignment.
            mapping_B.counter--;
        } else {
            // B is unassigned or weak and next_saddr is free in A's chunk:
            // clear any stale SP-AMC slot before assigning B after A.
            if (mapping_B.counter == 1) {
                invalidateSPMapping(mapping_B.address, is_secure,
                                    correlated_addr_B);
            }
            mapping_B.address = next_saddr;
            mapping_B.counter.reset();
            mapping_B.counter++;
            addStructuralToPhysicalEntry(next_saddr, is_secure,
                                         correlated_addr_B);
        }
    }
}

IrregularStreamBuffer::AddressMapping&
IrregularStreamBuffer::getPSMapping(Addr paddr, bool is_secure)
{
    Addr amc_address = paddr / prefetchCandidatesPerEntry;
    Addr map_index   = paddr % prefetchCandidatesPerEntry;
    AddressMappingEntry *ps_entry =
        psAddressMappingCache.findEntry({amc_address, is_secure});
    if (ps_entry != nullptr) {
        // A PS-AMC line already exists
        psAddressMappingCache.accessEntry(ps_entry);
    } else {
        ps_entry = psAddressMappingCache.findVictim({amc_address, is_secure});
        assert(ps_entry != nullptr);

        psAddressMappingCache.insertEntry({amc_address, is_secure}, ps_entry);
    }
    return ps_entry->mappings[map_index];
}

void
IrregularStreamBuffer::addStructuralToPhysicalEntry(
    Addr structural_address, bool is_secure, Addr physical_address)
{
    Addr amc_address = structural_address / prefetchCandidatesPerEntry;
    Addr map_index   = structural_address % prefetchCandidatesPerEntry;
    AddressMappingEntry *sp_entry =
        spAddressMappingCache.findEntry({amc_address, is_secure});
    if (sp_entry != nullptr) {
        spAddressMappingCache.accessEntry(sp_entry);
    } else {
        sp_entry = spAddressMappingCache.findVictim({amc_address, is_secure});
        assert(sp_entry != nullptr);

        spAddressMappingCache.insertEntry({amc_address, is_secure}, sp_entry);
    }
    AddressMapping &mapping = sp_entry->mappings[map_index];
    mapping.address = physical_address;
    mapping.counter.reset();
    mapping.counter++;
}

bool
IrregularStreamBuffer::isSPMappingFree(Addr structural_address, bool is_secure,
                                       Addr physical_address) const
{
    const Addr amc_address = structural_address / prefetchCandidatesPerEntry;
    const Addr map_index = structural_address % prefetchCandidatesPerEntry;
    const AddressMappingEntry *sp_entry =
        spAddressMappingCache.findEntry({amc_address, is_secure});
    if (sp_entry == nullptr) {
        return true;
    }
    const AddressMapping &mapping = sp_entry->mappings[map_index];
    return mapping.counter == 0 || mapping.address == physical_address;
}

void
IrregularStreamBuffer::invalidateSPMapping(Addr structural_address,
                                           bool is_secure,
                                           Addr physical_address)
{
    const Addr amc_address = structural_address / prefetchCandidatesPerEntry;
    const Addr map_index = structural_address % prefetchCandidatesPerEntry;
    AddressMappingEntry *sp_entry =
        spAddressMappingCache.findEntry({amc_address, is_secure});
    if (sp_entry == nullptr) {
        return;
    }
    AddressMapping &mapping = sp_entry->mappings[map_index];
    if (mapping.counter > 0 && mapping.address == physical_address) {
        mapping.address = 0;
        mapping.counter.reset();
    }
}

} // namespace prefetch
} // namespace gem5
