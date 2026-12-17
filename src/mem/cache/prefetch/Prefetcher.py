# Copyright (c) 2012, 2014, 2019, 2022-2025 Arm Limited
# Copyright (c) 2023 The University of Edinburgh
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Copyright (c) 2005 The Regents of The University of Michigan
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

from m5.citations import add_citation
from m5.objects.ClockedObject import ClockedObject
from m5.objects.IndexingPolicies import *
from m5.objects.ReplacementPolicies import *
from m5.objects.Tags import *
from m5.params import *
from m5.proxy import *
from m5.SimObject import *


class HWPProbeEvent:
    def __init__(self, prefetcher, obj, *listOfNames):
        self.obj = obj
        self.prefetcher = prefetcher
        self.names = listOfNames

    def register(self):
        if self.obj:
            for name in self.names:
                self.prefetcher.getCCObject().addEventProbe(
                    self.obj.getCCObject(), name
                )


class BasePrefetcher(ClockedObject):
    type = "BasePrefetcher"
    abstract = True
    cxx_class = "gem5::prefetch::Base"
    cxx_header = "mem/cache/prefetch/base.hh"
    cxx_exports = [PyBindMethod("addEventProbe"), PyBindMethod("addMMU")]
    sys = Param.System(Parent.any, "System this prefetcher belongs to")

    # Get the block size from the parent (system)
    block_size = Param.Int(Parent.cache_line_size, "Block size in bytes")

    on_miss = Param.Bool(False, "Only notify prefetcher on misses")
    on_read = Param.Bool(True, "Notify prefetcher on reads")
    on_write = Param.Bool(True, "Notify prefetcher on writes")
    on_data = Param.Bool(True, "Notify prefetcher on data accesses")
    on_inst = Param.Bool(True, "Notify prefetcher on instruction accesses")
    prefetch_on_access = Param.Bool(
        False,
        "Notify the hardware prefetcher on every access (not just misses)",
    )
    prefetch_on_pf_hit = Param.Bool(
        True,
        "Notify the hardware prefetcher on hit on prefetched lines",
    )
    use_virtual_addresses = Param.Bool(
        False, "Use virtual addresses for prefetching"
    )
    cross_pages = Param.Bool(
        False,
        "Allow physical-address prefetches to cross page boundaries "
        "without an MMU",
    )
    page_bytes = Param.MemorySize(
        "4KiB", "Size of pages for virtual addresses"
    )

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self._events = []
        self._mmus = []

    def addEvent(self, newObject):
        self._events.append(newObject)

    # Describe the MMU and the probes to the C++ object.
    # prefetch::Base::regProbeListeners() connects the listeners later.
    def createCCObject(self):
        super().createCCObject()

        for mmu in self._mmus:
            self.getCCObject().addMMU(mmu.getCCObject())
        for event in self._events:
            event.register()

    def listenFromProbe(self, simObj, *probeNames):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be of SimObject type")
        if len(probeNames) <= 0:
            raise TypeError("probeNames must have at least one element")
        self.addEvent(HWPProbeEvent(self, simObj, *probeNames))

    def registerMMU(self, simObj):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be a SimObject type")
        self._mmus.append(simObj)


class MultiPrefetcher(BasePrefetcher):
    type = "MultiPrefetcher"
    cxx_class = "gem5::prefetch::Multi"
    cxx_header = "mem/cache/prefetch/multi.hh"

    prefetchers = VectorParam.BasePrefetcher([], "Array of prefetchers")


class QueuedPrefetcher(BasePrefetcher):
    type = "QueuedPrefetcher"
    abstract = True
    cxx_class = "gem5::prefetch::Queued"
    cxx_header = "mem/cache/prefetch/queued.hh"
    latency = Param.Int(1, "Latency for generated prefetches")
    queue_size = Param.Int(32, "Maximum number of queued prefetches")
    max_prefetch_requests_with_pending_translation = Param.Int(
        32,
        "Maximum number of queued prefetches that have a missing translation",
    )
    queue_squash = Param.Bool(True, "Squash queued prefetch on demand access")
    queue_filter = Param.Bool(True, "Don't queue redundant prefetches")
    cache_snoop = Param.Bool(
        False, "Snoop cache to eliminate redundant request"
    )

    tag_prefetch = Param.Bool(
        True, "Tag prefetch with PC of generating access"
    )

    # The throttle_control_percentage controls how many of the candidate
    # addresses generated by the prefetcher will be finally turned into
    # prefetch requests
    # - If set to 100, all candidates can be discarded (one request
    #   will always be allowed to be generated)
    # - Setting it to 0 will disable the throttle control, so requests are
    #   created for all candidates
    # - If set to 60, 40% of candidates will generate a request, and the
    #   remaining 60% will be generated depending on the current accuracy
    throttle_control_percentage = Param.Percent(
        0,
        "Percentage of requests \
        that can be throttled depending on the accuracy of the prefetcher.",
    )


class StridePrefetcherHashedSetAssociative(TaggedSetAssociative):
    type = "StridePrefetcherHashedSetAssociative"
    cxx_class = "gem5::prefetch::StridePrefetcherHashedSetAssociative"
    cxx_header = "mem/cache/prefetch/stride.hh"


class StridePrefetcher(QueuedPrefetcher):
    type = "StridePrefetcher"
    cxx_class = "gem5::prefetch::Stride"
    cxx_header = "mem/cache/prefetch/stride.hh"

    # Do not consult stride prefetcher on instruction accesses
    on_inst = False

    confidence_counter_bits = Param.Unsigned(
        3, "Number of bits of the confidence counter"
    )
    initial_confidence = Param.Unsigned(
        4, "Starting confidence of new entries"
    )
    confidence_threshold = Param.Percent(
        50, "Prefetch generation confidence threshold"
    )

    use_requestor_id = Param.Bool(True, "Use requestor id based history")

    use_cache_line_address = Param.Bool(
        True,
        "If this parameter is set to True, then the prefetcher will "
        "operate on cache line addresses, else it would operate on word "
        "addresses",
    )

    degree = Param.Int(4, "Number of prefetches to generate")
    distance = Param.Unsigned(
        0,
        "How far ahead of the demand stream to start prefetching. "
        "Skip this number of strides ahead of the first identified prefetch, "
        "then generate `degree` prefetches at `stride` intervals. "
        "A value of zero indicates no skip.",
    )

    table_assoc = Param.Int(4, "Associativity of the PC table")
    table_entries = Param.MemorySize("64", "Number of entries of the PC table")
    table_indexing_policy = Param.TaggedIndexingPolicy(
        StridePrefetcherHashedSetAssociative(
            entry_size=1, assoc=Parent.table_assoc, size=Parent.table_entries
        ),
        "Indexing policy of the PC table",
    )
    table_replacement_policy = Param.BaseReplacementPolicy(
        RandomRP(), "Replacement policy of the PC table"
    )


class TaggedPrefetcher(QueuedPrefetcher):
    type = "TaggedPrefetcher"
    cxx_class = "gem5::prefetch::Tagged"
    cxx_header = "mem/cache/prefetch/tagged.hh"

    degree = Param.Int(2, "Number of prefetches to generate")


class IndirectMemoryPrefetcher(QueuedPrefetcher):
    type = "IndirectMemoryPrefetcher"
    cxx_class = "gem5::prefetch::IndirectMemory"
    cxx_header = "mem/cache/prefetch/indirect_memory.hh"
    pt_table_entries = Param.MemorySize(
        "16", "Number of entries of the Prefetch Table"
    )
    pt_table_assoc = Param.Unsigned(16, "Associativity of the Prefetch Table")
    pt_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.pt_table_assoc,
            size=Parent.pt_table_entries,
        ),
        "Indexing policy of the pattern table",
    )
    pt_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the pattern table"
    )
    max_prefetch_distance = Param.Unsigned(16, "Maximum prefetch distance")
    num_indirect_counter_bits = Param.Unsigned(
        3, "Number of bits of the indirect counter"
    )
    ipd_table_entries = Param.MemorySize(
        "4", "Number of entries of the Indirect Pattern Detector"
    )
    ipd_table_assoc = Param.Unsigned(
        4, "Associativity of the Indirect Pattern Detector"
    )
    ipd_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.ipd_table_assoc,
            size=Parent.ipd_table_entries,
        ),
        "Indexing policy of the Indirect Pattern Detector",
    )
    ipd_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the Indirect Pattern Detector"
    )
    shift_values = VectorParam.Int([2, 3, 4, -3], "Shift values to evaluate")
    addr_array_len = Param.Unsigned(4, "Number of misses tracked")
    prefetch_threshold = Param.Unsigned(
        2, "Counter threshold to start the indirect prefetching"
    )
    stream_counter_threshold = Param.Unsigned(
        4, "Counter threshold to enable the stream prefetcher"
    )
    streaming_distance = Param.Unsigned(
        4, "Number of prefetches to generate when using the stream prefetcher"
    )


class SignaturePathPrefetcher(QueuedPrefetcher):
    type = "SignaturePathPrefetcher"
    cxx_class = "gem5::prefetch::SignaturePath"
    cxx_header = "mem/cache/prefetch/signature_path.hh"

    signature_shift = Param.UInt8(
        3, "Number of bits to shift when calculating a new signature"
    )
    signature_bits = Param.UInt16(12, "Size of the signature, in bits")
    signature_table_entries = Param.MemorySize(
        "1024", "Number of entries of the signature table"
    )
    signature_table_assoc = Param.Unsigned(
        2, "Associativity of the signature table"
    )
    signature_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.signature_table_assoc,
            size=Parent.signature_table_entries,
        ),
        "Indexing policy of the signature table",
    )
    signature_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the signature table"
    )

    num_counter_bits = Param.UInt8(
        3, "Number of bits of the saturating counters"
    )
    pattern_table_entries = Param.MemorySize(
        "4096", "Number of entries of the pattern table"
    )
    pattern_table_assoc = Param.Unsigned(
        1, "Associativity of the pattern table"
    )
    strides_per_pattern_entry = Param.Unsigned(
        4, "Number of strides stored in each pattern entry"
    )
    pattern_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.pattern_table_assoc,
            size=Parent.pattern_table_entries,
        ),
        "Indexing policy of the pattern table",
    )
    pattern_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the pattern table"
    )

    prefetch_confidence_threshold = Param.Float(
        0.5, "Minimum confidence to issue prefetches"
    )
    lookahead_confidence_threshold = Param.Float(
        0.75, "Minimum confidence to continue exploring lookahead entries"
    )


class SignaturePathPrefetcherV2(SignaturePathPrefetcher):
    type = "SignaturePathPrefetcherV2"
    cxx_class = "gem5::prefetch::SignaturePathV2"
    cxx_header = "mem/cache/prefetch/signature_path_v2.hh"

    signature_table_entries = "256"
    signature_table_assoc = 1
    pattern_table_entries = "512"
    pattern_table_assoc = 1
    num_counter_bits = 4
    prefetch_confidence_threshold = 0.25
    lookahead_confidence_threshold = 0.25

    global_history_register_entries = Param.MemorySize(
        "8", "Number of entries of global history register"
    )
    global_history_register_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.global_history_register_entries,
            size=Parent.global_history_register_entries,
        ),
        "Indexing policy of the global history register",
    )
    global_history_register_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the global history register"
    )


class SignaturePathPPFPrefetcher(QueuedPrefetcher):
    """Signature Path Prefetcher with Perceptron-Based Prefetch Filtering.

    Bhatia et al., "Perceptron-Based Prefetch Filtering", ISCA 2019.

    Ported from the SPP+PPF module of CMU-SAFARI/Pythia
    (prefetcher/ppf_dev*). Parameters default to that module's values.

    In gem5 Classic caches, this prefetcher requires a ``mostly_incl`` cache:
    ``mostly_excl`` invalidates clean lines inside ``access()`` before
    ``ppHit`` fires, which would invoke ``notifyEvict()`` before the demand
    hit is observed.
    """

    type = "SignaturePathPPFPrefetcher"
    cxx_class = "gem5::prefetch::SignaturePathPPF"
    cxx_header = "mem/cache/prefetch/signature_path_ppf.hh"

    prefetch_on_access = True
    prefetch_on_pf_hit = False
    on_miss = False
    on_inst = False
    on_write = True
    cache_snoop = True

    signature_table_entries = Param.Unsigned(
        256, "Number of entries in the signature table"
    )
    signature_table_tag_bits = Param.Unsigned(
        16, "Tag width of signature table entries, in bits"
    )
    pattern_table_sets = Param.Unsigned(
        2048, "Number of sets in the pattern table"
    )
    pattern_table_ways = Param.Unsigned(
        4, "Number of delta ways per pattern table set"
    )
    pattern_counter_bits = Param.Unsigned(
        4, "Width of pattern table saturating counters, in bits"
    )
    global_history_register_entries = Param.Unsigned(
        8, "Number of entries in the global history register"
    )
    perceptron_threshold_high = Param.Int(
        -5, "Perceptron sum threshold to issue an L2 prefetch"
    )
    perceptron_threshold_low = Param.Int(
        -15, "Perceptron sum threshold to continue lookahead"
    )
    training_threshold_positive = Param.Int(
        90, "Upper perceptron sum bound for reinforcement training"
    )
    training_threshold_negative = Param.Int(
        -80, "Lower perceptron sum bound for reinforcement training"
    )
    weight_bits = Param.Unsigned(5, "Bit width of signed perceptron weights")
    prefetch_table_index_bits = Param.Unsigned(
        10, "Index bit width of the prefetch filter table"
    )
    prefetch_table_tag_bits = Param.Unsigned(
        6, "Tag bit width of the prefetch filter table"
    )
    reject_table_index_bits = Param.Unsigned(
        10, "Index bit width of the reject filter table"
    )
    reject_table_tag_bits = Param.Unsigned(
        8, "Tag bit width of the reject filter table"
    )
    recent_pages = Param.Unsigned(
        6, "Number of recent pages tracked for per-page prefetch budgeting"
    )
    max_candidates = Param.Unsigned(
        100, "Maximum accepted lookahead candidates per observed access"
    )
    reject_table_candidate_limit = Param.Unsigned(
        32, "Maximum candidate count eligible to record in the reject table"
    )
    accuracy_counter_bits = Param.Unsigned(
        10, "Bit width of the global prefetch accuracy counters"
    )


class TriangelHistoryIndexing(TaggedSetAssociative):
    type = "TriangelHistoryIndexing"
    cxx_class = "gem5::prefetch::TriangelHistoryIndexing"
    cxx_header = "mem/cache/prefetch/triangel.hh"


class TriangelPrefetcher(QueuedPrefetcher):
    # Paper: Ainsworth and Mukhanov, Triangel: A High-Performance,
    # Accurate, Timely On-Chip Temporal Prefetcher, ISCA 2024. Defaults:
    # the artifact (SamAinsworth/gem5-triangel, commit bd4a8fe), with the
    # history table at its largest size, 1 MiB.
    type = "TriangelPrefetcher"
    cxx_class = "gem5::prefetch::Triangel"
    cxx_header = "mem/cache/prefetch/triangel.hh"

    # Train on misses and on hits to prefetched blocks. The targets are
    # physical addresses learnt from earlier misses, on any page.
    on_inst = False
    on_write = False
    on_miss = True
    prefetch_on_access = False
    prefetch_on_pf_hit = True
    cross_pages = True

    metadata_latency = Param.Cycles(
        25,
        "Cycles to read the history table, per read of a prefetch chain "
        "(5 more than the last-level cache's latency in the Triangel "
        "paper, where the table is held in that cache)",
    )
    degree = Param.Unsigned(
        4, "Most blocks prefetched per access with high pattern confidence"
    )
    should_lookahead = Param.Bool(
        True, "Store pairs two blocks apart for very regular PCs"
    )
    use_second_chance = Param.Bool(
        True, "Give an expected successor a second chance to come"
    )
    second_chance_set_by_access = Param.Bool(
        False,
        "Place a second-chance entry in the set of the block just accessed, "
        "as the artifact did, instead of the set of the successor it is "
        "tagged with; a later lookup then rarely finds it",
    )
    timed_second_chance = Param.Bool(
        True, "A second chance lasts 512 accesses"
    )
    use_reuse = Param.Bool(True, "Require reuse confidence")
    use_pattern = Param.Bool(True, "Require pattern confidence")
    use_high_pattern = Param.Bool(
        True, "Prefetch deeper only with high pattern confidence"
    )
    use_reuse_buffer = Param.Bool(True, "Use the metadata reuse buffer")
    perf_bias = Param.Bool(
        False,
        "Favour performance over metadata traffic: milder pattern penalties",
    )

    history_entries = Param.Unsigned(
        196608,
        "Entries of the history table: 12 per 64-byte line, 1 MiB in all",
    )
    history_line_entries = Param.Unsigned(
        12, "History entries per 64-byte line"
    )
    history_ways = Param.Unsigned(
        8,
        "Ways of a group of history table sets: in the artifact, the ways "
        "of the last-level cache the table takes at its largest. Sets the "
        "indexing",
    )
    history_table_assoc = Param.Unsigned(
        16,
        "Associativity of the history table: history_line_entries rounded "
        "up to a power of two",
    )
    history_table_entries = Param.MemorySize(
        "262144",
        "Entries of the history table, rounded as history_table_assoc is",
    )
    history_indexing_policy = Param.TaggedIndexingPolicy(
        TriangelHistoryIndexing(
            entry_size=1,
            assoc=Parent.history_table_assoc,
            size=Parent.history_table_entries,
        ),
        "Indexing policy of the history table",
    )
    history_replacement_policy = Param.BaseReplacementPolicy(
        RRIPRP(), "Replacement policy of the history table"
    )

    training_unit_assoc = Param.Unsigned(
        16, "Associativity of the training unit"
    )
    training_unit_entries = Param.MemorySize(
        "512", "Entries of the training unit (one per PC)"
    )
    training_unit_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.training_unit_assoc,
            size=Parent.training_unit_entries,
        ),
        "Indexing policy of the training unit",
    )
    training_unit_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the training unit"
    )

    sample_assoc = Param.Unsigned(2, "Associativity of the history sampler")
    sample_entries = Param.MemorySize("512", "Entries of the history sampler")
    sample_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1, assoc=Parent.sample_assoc, size=Parent.sample_entries
        ),
        "Indexing policy of the history sampler",
    )
    sample_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the history sampler"
    )
    second_chance_assoc = Param.Unsigned(
        2, "Associativity of the second-chance sampler"
    )
    second_chance_entries = Param.MemorySize(
        "64", "Entries of the second-chance sampler"
    )
    second_chance_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.second_chance_assoc,
            size=Parent.second_chance_entries,
        ),
        "Indexing policy of the second-chance sampler",
    )
    second_chance_replacement_policy = Param.BaseReplacementPolicy(
        FIFORP(), "Replacement policy of the second-chance sampler"
    )
    reuse_buffer_assoc = Param.Unsigned(
        2, "Associativity of the metadata reuse buffer"
    )
    reuse_buffer_entries = Param.MemorySize(
        "256", "Entries of the metadata reuse buffer"
    )
    reuse_buffer_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.reuse_buffer_assoc,
            size=Parent.reuse_buffer_entries,
        ),
        "Indexing policy of the metadata reuse buffer",
    )
    reuse_buffer_replacement_policy = Param.BaseReplacementPolicy(
        FIFORP(), "Replacement policy of the metadata reuse buffer"
    )


class AccessMapPatternMatching(ClockedObject):
    type = "AccessMapPatternMatching"
    cxx_class = "gem5::prefetch::AccessMapPatternMatching"
    cxx_header = "mem/cache/prefetch/access_map_pattern_matching.hh"

    block_size = Param.Unsigned(
        Parent.block_size,
        "Cacheline size used by the prefetcher using this object",
    )

    limit_stride = Param.Unsigned(
        0, "Limit the strides checked up to -X/X, if 0, disable the limit"
    )
    start_degree = Param.Unsigned(
        4, "Initial degree (Maximum number of prefetches generated"
    )
    hot_zone_size = Param.MemorySize("2KiB", "Memory covered by a hot zone")
    access_map_table_entries = Param.MemorySize(
        "256", "Number of entries in the access map table"
    )
    access_map_table_assoc = Param.Unsigned(
        8, "Associativity of the access map table"
    )
    access_map_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.access_map_table_assoc,
            size=Parent.access_map_table_entries,
        ),
        "Indexing policy of the access map table",
    )
    access_map_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the access map table"
    )
    high_coverage_threshold = Param.Float(
        0.25, "A prefetch coverage factor bigger than this is considered high"
    )
    low_coverage_threshold = Param.Float(
        0.125, "A prefetch coverage factor smaller than this is considered low"
    )
    high_accuracy_threshold = Param.Float(
        0.5, "A prefetch accuracy factor bigger than this is considered high"
    )
    low_accuracy_threshold = Param.Float(
        0.25, "A prefetch accuracy factor smaller than this is considered low"
    )
    high_cache_hit_threshold = Param.Float(
        0.875, "A cache hit ratio bigger than this is considered high"
    )
    low_cache_hit_threshold = Param.Float(
        0.75, "A cache hit ratio smaller than this is considered low"
    )
    epoch_cycles = Param.Cycles(256000, "Cycles in an epoch period")
    offchip_memory_latency = Param.Latency(
        "30ns", "Memory latency used to compute the required memory bandwidth"
    )


class AMPMPrefetcher(QueuedPrefetcher):
    type = "AMPMPrefetcher"
    cxx_class = "gem5::prefetch::AMPM"
    cxx_header = "mem/cache/prefetch/access_map_pattern_matching.hh"
    ampm = Param.AccessMapPatternMatching(
        AccessMapPatternMatching(), "Access Map Pattern Matching object"
    )


class DeltaCorrelatingPredictionTables(SimObject):
    type = "DeltaCorrelatingPredictionTables"
    cxx_class = "gem5::prefetch::DeltaCorrelatingPredictionTables"
    cxx_header = "mem/cache/prefetch/delta_correlating_prediction_tables.hh"
    deltas_per_entry = Param.Unsigned(
        20, "Number of deltas stored in each table entry"
    )
    delta_bits = Param.Unsigned(12, "Bits per delta")
    delta_mask_bits = Param.Unsigned(
        8, "Lower bits to mask when comparing deltas"
    )
    table_entries = Param.MemorySize("128", "Number of entries in the table")
    table_assoc = Param.Unsigned(128, "Associativity of the table")
    table_indexing_policy = Param.BaseIndexingPolicy(
        SetAssociative(
            entry_size=1, assoc=Parent.table_assoc, size=Parent.table_entries
        ),
        "Indexing policy of the table",
    )
    table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the table"
    )


class DCPTPrefetcher(QueuedPrefetcher):
    type = "DCPTPrefetcher"
    cxx_class = "gem5::prefetch::DCPT"
    cxx_header = "mem/cache/prefetch/delta_correlating_prediction_tables.hh"
    dcpt = Param.DeltaCorrelatingPredictionTables(
        DeltaCorrelatingPredictionTables(),
        "Delta Correlating Prediction Tables object",
    )


class IrregularStreamBufferPrefetcher(QueuedPrefetcher):
    type = "IrregularStreamBufferPrefetcher"
    cxx_class = "gem5::prefetch::IrregularStreamBuffer"
    cxx_header = "mem/cache/prefetch/irregular_stream_buffer.hh"

    num_counter_bits = Param.Unsigned(
        2, "Number of bits of the confidence counter"
    )
    chunk_size = Param.Unsigned(
        256, "Maximum number of addresses in a temporal stream"
    )
    degree = Param.Unsigned(4, "Number of prefetches to generate")
    training_unit_assoc = Param.Unsigned(
        128, "Associativity of the training unit"
    )
    training_unit_entries = Param.MemorySize(
        "128", "Number of entries of the training unit"
    )
    training_unit_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.training_unit_assoc,
            size=Parent.training_unit_entries,
        ),
        "Indexing policy of the training unit",
    )
    training_unit_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the training unit"
    )

    prefetch_candidates_per_entry = Param.Unsigned(
        16, "Number of prefetch candidates stored in a SP-AMC entry"
    )
    address_map_cache_assoc = Param.Unsigned(
        128, "Associativity of the PS/SP AMCs"
    )
    address_map_cache_entries = Param.MemorySize(
        "128", "Number of entries of the PS/SP AMCs"
    )
    ps_address_map_cache_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.address_map_cache_assoc,
            size=Parent.address_map_cache_entries,
        ),
        "Indexing policy of the Physical-to-Structural Address Map Cache",
    )
    ps_address_map_cache_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of the Physical-to-Structural Address Map Cache",
    )
    sp_address_map_cache_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.address_map_cache_assoc,
            size=Parent.address_map_cache_entries,
        ),
        "Indexing policy of the Structural-to-Physical Address Mao Cache",
    )
    sp_address_map_cache_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(),
        "Replacement policy of the Structural-to-Physical Address Map Cache",
    )


class SlimAccessMapPatternMatching(AccessMapPatternMatching):
    start_degree = 2
    limit_stride = 4


class SlimDeltaCorrelatingPredictionTables(DeltaCorrelatingPredictionTables):
    table_entries = "256"
    table_assoc = 256
    deltas_per_entry = 9


class SlimAMPMPrefetcher(QueuedPrefetcher):
    type = "SlimAMPMPrefetcher"
    cxx_class = "gem5::prefetch::SlimAMPM"
    cxx_header = "mem/cache/prefetch/slim_ampm.hh"

    ampm = Param.AccessMapPatternMatching(
        SlimAccessMapPatternMatching(), "Access Map Pattern Matching object"
    )
    dcpt = Param.DeltaCorrelatingPredictionTables(
        SlimDeltaCorrelatingPredictionTables(),
        "Delta Correlating Prediction Tables object",
    )


class BOPPrefetcher(QueuedPrefetcher):
    type = "BOPPrefetcher"
    cxx_class = "gem5::prefetch::BOP"
    cxx_header = "mem/cache/prefetch/bop.hh"
    score_max = Param.Unsigned(31, "Max. score to update the best offset")
    round_max = Param.Unsigned(100, "Max. round to update the best offset")
    bad_score = Param.Unsigned(10, "Score at which the HWP is disabled")
    rr_size = Param.Unsigned(64, "Number of entries of each RR bank")
    tag_bits = Param.Unsigned(12, "Bits used to store the tag")
    offset_list_size = Param.Unsigned(
        46, "Number of entries in the offsets list"
    )
    negative_offsets_enable = Param.Bool(
        True,
        "Initialize the offsets list also with negative values \
                (i.e. the table will have half of the entries with positive \
                offsets and the other half with negative ones)",
    )
    delay_queue_enable = Param.Bool(True, "Enable the delay queue")
    delay_queue_size = Param.Unsigned(
        15, "Number of entries in the delay queue"
    )
    delay_queue_cycles = Param.Cycles(
        60,
        "Cycles to delay a write in the left RR table from the delay \
                queue",
    )

    # BOP is a degree one prefetcher
    degree = Param.Int(1, "Number of prefetches to generate")

    queue_squash = True
    queue_filter = True
    cache_snoop = True
    prefetch_on_pf_hit = True
    on_miss = True
    on_inst = False


class PythiaPrefetcher(QueuedPrefetcher):
    """Pythia, a prefetcher that learns with reinforcement learning.

    Bera et al., "Pythia: A Customizable Hardware Prefetching Framework
    Using Online Reinforcement Learning", MICRO 2021,
    https://arxiv.org/abs/2109.12021

    This is the Pythia module of the 4th Data Prefetching Championship
    (CMU-SAFARI/ChampSim, prefetcher/pythia). The parameters default to
    that module's values, except high_bandwidth_level: its default, 3,
    is the 2-bit equivalent of the module's threshold of 12 on its
    16-level scale. It is meant for the L2, where it observes every load
    and prefetch that the L1s send it. With Ruby/CHI, set
    upstream_prefetch_trains_prefetcher on the cache so that the
    prefetches of an upper level reach it. On Ruby/CHI the prefetcher
    does not see software prefetches, which the classic caches report as
    loads.

    Stores, writebacks, instruction fetches and page-table walks are
    never shown to the agent, which learns from loads and prefetches only.
    Writes are not filtered by the base prefetcher (on_write is True), so
    every write that it passes on reaches Pythia::notify and then
    Queued::notify, as for any queued prefetcher: a store, which Ruby/CHI
    reports as a write command, and a writeback squash the queued
    prefetches of their block. The base prefetcher still drops clean
    evicts and clean writebacks (CleanEvict, WritebackClean).
    """

    type = "PythiaPrefetcher"
    cxx_class = "gem5::prefetch::Pythia"
    cxx_header = "mem/cache/prefetch/pythia.hh"

    # The agent learns from every demand load, hit or miss, and from the
    # prefetches of the level above, as the module does. Writes are not
    # filtered here (on_write stays True): every write that the base
    # prefetcher passes on reaches Pythia::notify, which keeps it away from
    # the agent itself, and then Queued::notify, which squashes the queued
    # prefetches of its block, as for any queued prefetcher.
    prefetch_on_access = True
    prefetch_on_pf_hit = False
    # Pythia is a data prefetcher: the DPC4 module sees no instruction
    # fetches
    on_inst = False

    alpha = Param.Float(0.006508802942367162, "Learning rate")
    gamma = Param.Float(0.556300959940946, "Discount factor")
    epsilon = Param.Float(
        0.0018228444309622588, "Probability of choosing a random action"
    )
    seed = Param.UInt32(200, "Seed of the exploration random numbers")
    actions = VectorParam.Int(
        [1, 3, 4, 5, 10, 11, 12, 22, 23, 30, 32, -1, -3, -6, 0],
        "Block deltas the agent chooses from, 0 meaning no prefetch",
    )

    signature_table_size = Param.Unsigned(
        64, "Pages whose access history is kept"
    )
    prefetch_tracker_size = Param.Unsigned(
        256, "Actions kept until they are rewarded and trained on"
    )
    action_tracker_size = Param.Unsigned(
        2, "Actions remembered per page to choose the prefetch degree"
    )

    reward_correct_timely = Param.Int(
        20, "Reward when the block was demanded after it was filled"
    )
    reward_correct_untimely = Param.Int(
        12, "Reward when the block was demanded before it was filled"
    )
    reward_incorrect = Param.Int(-8, "Reward when the block was not demanded")
    reward_none = Param.Int(-4, "Reward when the action was no prefetch")
    reward_out_of_bounds = Param.Int(
        -12, "Reward when the delta pointed outside the page"
    )

    high_bandwidth_reward_correct_timely = Param.Int(
        20,
        "Reward when the block was demanded after it was filled, at high "
        "bandwidth",
    )
    high_bandwidth_reward_correct_untimely = Param.Int(
        12,
        "Reward when the block was demanded before it was filled, at high "
        "bandwidth",
    )
    high_bandwidth_reward_incorrect = Param.Int(
        -14, "Reward when the block was not demanded, at high bandwidth"
    )
    high_bandwidth_reward_none = Param.Int(
        -2, "Reward when the action was no prefetch, at high bandwidth"
    )
    high_bandwidth_reward_out_of_bounds = Param.Int(
        -12,
        "Reward when the delta pointed outside the page, at high bandwidth",
    )

    degree_thresholds = VectorParam.Int(
        [1, 3, 8],
        "Ascending limits of the confidence of an action on its page: "
        "degrees[i] applies up to limit i, the last degree beyond them; an "
        "action not yet tracked on its page has degree 1",
    )
    degrees = VectorParam.Int(
        [1, 2, 4, 6],
        "Prefetch degrees, from 1 to 64, one more than degree_thresholds",
    )
    high_bandwidth_degree_thresholds = VectorParam.Int(
        [1, 3, 8], "degree_thresholds at high bandwidth"
    )
    high_bandwidth_degrees = VectorParam.Int(
        [1, 2, 4, 6], "degrees at high bandwidth, from 1 to 64"
    )

    num_tilings = VectorParam.Unsigned(
        [3, 3],
        "Tilings of the Q-table of the PC feature and of the PC and delta "
        "feature",
    )
    num_tiles = VectorParam.Unsigned(
        [128, 128],
        "Tiles of each tiling of the Q-table of the PC feature and of the "
        "PC and delta feature",
    )

    high_bandwidth_level = Param.Unsigned(
        3,
        "Memory bandwidth level, 0 to 3, from which the bandwidth is high; "
        "4 never",
    )


class SmsPrefetcher(QueuedPrefetcher):
    # Paper: https://web.eecs.umich.edu/~twenisch/papers/isca06.pdf
    type = "SmsPrefetcher"
    cxx_class = "gem5::prefetch::Sms"
    cxx_header = "mem/cache/prefetch/sms.hh"
    ft_size = Param.Unsigned(64, "Size of Filter and Active generation table")
    pht_size = Param.Unsigned(16384, "Size of pattern history table")
    region_size = Param.Unsigned(4096, "Spatial region size")

    queue_squash = True
    queue_filter = True
    cache_snoop = True
    prefetch_on_access = True
    on_inst = False


class SBOOEPrefetcher(QueuedPrefetcher):
    type = "SBOOEPrefetcher"
    cxx_class = "gem5::prefetch::SBOOE"
    cxx_header = "mem/cache/prefetch/sbooe.hh"
    latency_buffer_size = Param.Int(32, "Entries in the latency buffer")
    sequential_prefetchers = Param.Int(9, "Number of sequential prefetchers")
    sandbox_entries = Param.Int(1024, "Size of the address buffer")
    score_threshold_pct = Param.Percent(
        25,
        "Min. threshold to issue a \
        prefetch. The value is the percentage of sandbox entries to use",
    )


class STeMSPrefetcher(QueuedPrefetcher):
    type = "STeMSPrefetcher"
    cxx_class = "gem5::prefetch::STeMS"
    cxx_header = "mem/cache/prefetch/spatio_temporal_memory_streaming.hh"

    spatial_region_size = Param.MemorySize(
        "2KiB", "Memory covered by a hot zone"
    )
    active_generation_table_entries = Param.MemorySize(
        "64", "Number of entries in the active generation table"
    )
    active_generation_table_assoc = Param.Unsigned(
        64, "Associativity of the active generation table"
    )
    active_generation_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.active_generation_table_assoc,
            size=Parent.active_generation_table_entries,
        ),
        "Indexing policy of the active generation table",
    )
    active_generation_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the active generation table"
    )

    pattern_sequence_table_entries = Param.MemorySize(
        "16384", "Number of entries in the pattern sequence table"
    )
    pattern_sequence_table_assoc = Param.Unsigned(
        16384, "Associativity of the pattern sequence table"
    )
    pattern_sequence_table_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1,
            assoc=Parent.pattern_sequence_table_assoc,
            size=Parent.pattern_sequence_table_entries,
        ),
        "Indexing policy of the pattern sequence table",
    )
    pattern_sequence_table_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the pattern sequence table"
    )

    region_miss_order_buffer_entries = Param.Unsigned(
        131072, "Number of entries of the Region Miss Order Buffer"
    )
    add_duplicate_entries_to_rmob = Param.Bool(
        True, "Add duplicate entries to RMOB"
    )
    reconstruction_entries = Param.Unsigned(
        256, "Number of reconstruction entries"
    )


class HWPProbeEventRetiredInsts(HWPProbeEvent):
    def register(self):
        if self.obj:
            for name in self.names:
                self.prefetcher.getCCObject().addEventProbeRetiredInsts(
                    self.obj.getCCObject(), name
                )


class PIFPrefetcher(QueuedPrefetcher):
    type = "PIFPrefetcher"
    cxx_class = "gem5::prefetch::PIF"
    cxx_header = "mem/cache/prefetch/pif.hh"
    cxx_exports = [PyBindMethod("addEventProbeRetiredInsts")]

    prec_spatial_region_bits = Param.Unsigned(
        2, "Number of preceding addresses in the spatial region"
    )
    succ_spatial_region_bits = Param.Unsigned(
        8, "Number of subsequent addresses in the spatial region"
    )
    compactor_entries = Param.Unsigned(2, "Entries in the temp. compactor")
    stream_address_buffer_entries = Param.Unsigned(7, "Entries in the SAB")
    history_buffer_size = Param.Unsigned(16, "Entries in the history buffer")

    index_entries = Param.MemorySize("64", "Number of entries in the index")
    index_assoc = Param.Unsigned(64, "Associativity of the index")
    index_indexing_policy = Param.TaggedIndexingPolicy(
        TaggedSetAssociative(
            entry_size=1, assoc=Parent.index_assoc, size=Parent.index_entries
        ),
        "Indexing policy of the index",
    )
    index_replacement_policy = Param.BaseReplacementPolicy(
        LRURP(), "Replacement policy of the index"
    )

    def listenFromProbeRetiredInstructions(self, simObj):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be of SimObject type")
        self.addEvent(
            HWPProbeEventRetiredInsts(self, simObj, "RetiredInstsPC")
        )


class FetchDirectedPrefetcher(BasePrefetcher):
    type = "FetchDirectedPrefetcher"
    cxx_class = "gem5::prefetch::FetchDirectedPrefetcher"
    cxx_header = "mem/cache/prefetch/fdp.hh"
    cxx_exports = [PyBindMethod("setCache")]

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self._cache = None

    def createCCObject(self):
        super().createCCObject()

        if self._cache:
            self.getCCObject().setCache(self._cache.getCCObject())

    def registerCache(self, simObj):
        if not isinstance(simObj, SimObject):
            raise TypeError("argument must be a SimObject type")
        self._cache = simObj

    cpu = Param.BaseCPU(Parent.any, "The CPU to train the predictor")

    latency = Param.Cycles(1, "Latency for generated prefetches")
    pfq_size = Param.Unsigned(64, "Maximum number of queued prefetches")
    tq_size = Param.Unsigned(64, "Maximum number of outstanding translations")

    mark_req_as_prefetch = Param.Bool(
        True,
        "Mark memory requests as prefetches. Allows different handlings of "
        "request. E.g. the Arm TLB drops prefetch requests on a miss.",
    )
    squash_prefetches = Param.Bool(
        True,
        "Squash the prefetch associated with a fetch target in case it gets "
        "removded fron the the FTQ (Fetch consumes it or a pipeline flush).",
    )
    cache_snoop = Param.Bool(
        True,
        "Snoop the icache (if present) and do not enqueue prefetches for "
        "blocks already in the cache.",
    )


add_citation(
    FetchDirectedPrefetcher,
    """@inproceedings{10.1145/3613424.3614258,
  author    = {Schall, David and
               Sandberg, Andreas and
               Grot, Boris},
  title     = {Warming Up a Cold Front-End with Ignite},
  year      = {2023},
  publisher = {Association for Computing Machinery},
  address   = {Toronto, ON, Canada},
  doi       = {10.1145/3613424.3614258},
  booktitle = {Proceedings of the 56th Annual IEEE/ACM International Symposium on Microarchitecture (MICRO '23)},
  series    = {MICRO'23}
}
""",
)
