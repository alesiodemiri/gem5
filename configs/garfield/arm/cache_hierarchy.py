# Copyright (c) 2025 Technical University of Munich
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

"""Neoverse V2 classic cache hierarchy for the garfield ARM SE config.

Per core: private L1I (with FDP + tagged instruction prefetch), L1D (with
the Stride+SMS stack from the L1D class), a private L2 (configurable
prefetcher list, defaulting to BOP from the L2 class), and an
MMU/page-table-walker cache, all behind a per-core L2 crossbar.
Prefetching is controlled by the constructor flags
(enable_fdp / enable_l1d_prefetch / enable_l2_prefetch / l2_prefetchers).
"""

from collections.abc import Sequence
from typing import (
    Optional,
)

from m5.objects import (
    AMPMPrefetcher,
    BOPPrefetcher,
    DCPTPrefetcher,
    FetchDirectedPrefetcher,
    IrregularStreamBufferPrefetcher,
    L2XBar,
    MultiPrefetcher,
    PythiaPrefetcher,
    SBOOEPrefetcher,
    SignaturePathPPFPrefetcher,
    SignaturePathPrefetcher,
    SignaturePathPrefetcherV2,
    SlimAMPMPrefetcher,
    SmsPrefetcher,
    StridePrefetcher,
    StridePrefetcherHashedSetAssociative,
    TaggedPrefetcher,
    TriangelPrefetcher,
)
from m5.params import NULL
from m5.proxy import Parent

from gem5.components.boards.abstract_board import AbstractBoard
from gem5.components.cachehierarchies.classic.caches.mmu_cache import (
    MMUCache,
)
from gem5.components.cachehierarchies.classic.private_l1_private_l2_cache_hierarchy import (
    PrivateL1PrivateL2CacheHierarchy,
)

from . import neoverse_v2


def _make_isb_prefetcher():
    return IrregularStreamBufferPrefetcher(
        on_inst=False,
        cache_snoop=True,
        cross_pages=True,
    )


def _make_isb_large_prefetcher():
    return IrregularStreamBufferPrefetcher(
        on_inst=False,
        cache_snoop=True,
        cross_pages=True,
        chunk_size=64,
        prefetch_candidates_per_entry=16,
        training_unit_entries="512",
        training_unit_assoc=16,
        training_unit_indexing_policy=StridePrefetcherHashedSetAssociative(
            entry_size=1,
            assoc=Parent.training_unit_assoc,
            size=Parent.training_unit_entries,
        ),
        address_map_cache_entries="8192",
        address_map_cache_assoc=16,
        ps_address_map_cache_indexing_policy=(
            StridePrefetcherHashedSetAssociative(
                entry_size=1,
                assoc=Parent.address_map_cache_assoc,
                size=Parent.address_map_cache_entries,
            )
        ),
    )


L2_PREFETCHER_FACTORIES = {
    "ampm": AMPMPrefetcher,
    "bop": BOPPrefetcher,
    "dcpt": DCPTPrefetcher,
    "isb": _make_isb_prefetcher,
    "isb-large": _make_isb_large_prefetcher,
    "pythia": PythiaPrefetcher,
    "sbooe": SBOOEPrefetcher,
    "slimampm": SlimAMPMPrefetcher,
    "sms": SmsPrefetcher,
    "spp": SignaturePathPrefetcher,
    "spp-ppf": SignaturePathPPFPrefetcher,
    "sppv2": SignaturePathPrefetcherV2,
    "stride": StridePrefetcher,
    "tagged": TaggedPrefetcher,
    "triangel": TriangelPrefetcher,
}

L2_PREFETCHERS = tuple(L2_PREFETCHER_FACTORIES.keys())


def _make_l2_prefetcher(names: Sequence[str]):
    """Build the L2 prefetcher SimObject for ``names``.

    Empty list -> ``NULL``; single name -> that prefetcher directly;
    multiple names -> ``MultiPrefetcher`` combining all of them.
    """
    if not names:
        return NULL
    objs = [L2_PREFETCHER_FACTORIES[name]() for name in names]
    if len(objs) == 1:
        return objs[0]
    return MultiPrefetcher(prefetchers=objs)


class NeoverseV2CacheHierarchy(PrivateL1PrivateL2CacheHierarchy):
    """Neoverse V2 private L1/L2 hierarchy with prefetcher toggles."""

    def __init__(
        self,
        enable_fdp: bool = True,
        enable_l1d_prefetch: bool = True,
        enable_l2_prefetch: bool = True,
        l2_prefetchers: Sequence[str] | None = None,
    ) -> None:
        # Sizes here are unused (incorporate_cache builds the real caches
        # from the neoverse_v2 classes); passed for documentation only.
        super().__init__(l1d_size="64KiB", l1i_size="64KiB", l2_size="2MiB")
        self._enable_fdp = enable_fdp
        self._enable_l1d_prefetch = enable_l1d_prefetch
        if l2_prefetchers is not None:
            resolved = [name.lower() for name in l2_prefetchers]
            unknown = [
                name
                for name in resolved
                if name not in L2_PREFETCHER_FACTORIES
            ]
            if unknown:
                raise ValueError(
                    f"Unknown L2 prefetcher(s): {', '.join(unknown)}. "
                    f"Supported: {', '.join(L2_PREFETCHERS)}"
                )
            self._l2_prefetchers = resolved
        elif enable_l2_prefetch:
            self._l2_prefetchers = ["bop"]
        else:
            self._l2_prefetchers = []
        self._enable_l2_prefetch = bool(self._l2_prefetchers)

    def incorporate_cache(self, board: AbstractBoard) -> None:
        num_cores = board.get_processor().get_num_cores()

        board.connect_system_port(self.membus.cpu_side_ports)
        for _, port in board.get_memory().get_mem_ports():
            self.membus.mem_side_ports = port

        self.l1icaches = [neoverse_v2.L1I() for _ in range(num_cores)]
        self.l1dcaches = [neoverse_v2.L1D() for _ in range(num_cores)]
        self.l2buses = [L2XBar() for _ in range(num_cores)]
        self.l2caches = [neoverse_v2.L2() for _ in range(num_cores)]
        self.mmucaches = [MMUCache(size="8KiB") for _ in range(num_cores)]
        self.mmubuses = [L2XBar(width=64) for _ in range(num_cores)]

        for i in range(num_cores):
            cpu = board.get_processor().get_cores()[i].core

            # L1I: optional FDP (decoupled front-end) + baseline tagged pf.
            self.l1icaches[i].prefetcher = MultiPrefetcher()
            if self._enable_fdp:
                fdp = FetchDirectedPrefetcher(
                    use_virtual_addresses=True, cpu=cpu
                )
                fdp.registerCache(self.l1icaches[i])
                self.l1icaches[i].prefetcher.prefetchers.append(fdp)
            self.l1icaches[i].prefetcher.prefetchers.append(
                TaggedPrefetcher(use_virtual_addresses=True)
            )
            for pf in self.l1icaches[i].prefetcher.prefetchers:
                pf.registerMMU(cpu.mmu)

            # L1D Stride+SMS stack is defined on the L1D class; detach it
            # for ablation.
            if not self._enable_l1d_prefetch:
                self.l1dcaches[i].prefetcher = NULL

            # L2 prefetcher(s): empty disables, one attaches directly,
            # multiple attach via MultiPrefetcher.
            self.l2caches[i].prefetcher = _make_l2_prefetcher(
                self._l2_prefetchers
            )

        if board.has_coherent_io():
            self._setup_io_cache(board)

        for i, cpu in enumerate(board.get_processor().get_cores()):
            cpu.connect_icache(self.l1icaches[i].cpu_side)
            self.l1icaches[i].mem_side = self.l2buses[i].cpu_side_ports

            cpu.connect_dcache(self.l1dcaches[i].cpu_side)
            self.l1dcaches[i].mem_side = self.l2buses[i].cpu_side_ports

            self.mmucaches[i].mem_side = self.l2buses[i].cpu_side_ports
            self.mmubuses[i].mem_side_ports = self.mmucaches[i].cpu_side

            self.l2buses[i].mem_side_ports = self.l2caches[i].cpu_side
            self.membus.cpu_side_ports = self.l2caches[i].mem_side

            cpu.connect_walker_ports(
                self.mmubuses[i].cpu_side_ports,
                self.mmubuses[i].cpu_side_ports,
            )
            cpu.connect_interrupt()
