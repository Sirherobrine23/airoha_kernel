.. SPDX-License-Identifier: GPL-2.0-only

Airoha/EcoNet transmit segmentation
==================================

The Airoha/EcoNet Ethernet driver builds in native TSO and scatter-gather
support for the following SoCs:

.. list-table::
   :header-rows: 1

   * - SoC
     - Version
     - Datapath
   * - EN751627
     - v1
     - Linked QDMA descriptors; TSO in TX word 1 bit 28
   * - EN7528
     - v1
     - Linked QDMA descriptors; TSO in TX word 1 bit 28
   * - EN7580
     - v1
     - Linked QDMA descriptors; TSO in TX word 0 bit 10
   * - EN7523
     - v2
     - Two PDMA TX rings in the existing FE resource
   * - AN7552 / AN7563
     - v2
     - Two PDMA TX rings in the existing FE resource
   * - EN7581
     - v2
     - Two PDMA TX rings in the existing FE resource
   * - AN7583
     - v2
     - Two PDMA TX rings in the existing FE resource

TSO v1 and TSO v2 share MSS encoding in the TCP checksum field, but use
different transmit engines. On TSO v1 SoCs, QDMA sends segmented and
scatter-gather frames using linked TX descriptors. On TSO v2 SoCs, the driver
sends nonlinear packets, including ordinary SG packets without GSO, through the
dedicated PDMA TX engine, while linear packets continue to use QDMA. Setting
only the TSO bit on a fragmented QDMA chain does not implement v2.

PDMA completion uses the named ``pdma`` interrupt when provided by the DT,
falling back to timer-driven TX NAPI polling when the interrupt is unavailable.
Both DONE and the DMA index must indicate completion before a buffer is
unmapped. Polling continues while descriptors remain, including after the
final packet of a connection. Interface shutdown drains PDMA and resets it
before releasing buffers which have not completed.

TSO v2 requires the Ethernet reset named ``tdma``. If the device tree does
not provide a ``tdma`` reset, TSO v2 stays disabled and GDM2 falls back to
linear software TX where needed (such as EN7523 GDM2). The older reset named
``pdma`` actually resets QDMA0/LAN on these SoCs: using it during an interface
stop destroys the live LAN queue configuration, so it must never be used to
flush the TSO engine.

Native TSO accepts plain TCP over IPv4 or IPv6, up to 65535 bytes per skb.
IP options, IPv6 extension headers, tunnels and other GSO types are
segmented in software. VLAN devices inherit the corresponding TX features.

Board validation
----------------

Compilation and simulated DMA ownership tests do not establish hardware
correctness. Test each board and each output path:

* Start with checksum offload and SG enabled, with TSO disabled via
  ``ethtool -K``. Exercise both directions, VLAN traffic and concurrent queues.
* Enable TSO and exercise TCP over IPv4 and IPv6, including local TCP
  output and forwarding of packets aggregated by GRO.
* Check the final packet of short connections as well as sustained load.
  BQL inflight bytes must return to zero after the traffic drains.
* Repeat interface stop/start under load. Validate with and without PPE
  offload; its conntrack flags alone do not establish that the CPU TX
  segmentation path was exercised.

On TSO v2 SoCs, disabling only TSO still leaves the SG reassembly path in use.
To return to linear software TX during diagnosis, disable SG and TSO together,
for example::

  ethtool -K eth0 tso off gso off sg off

PDMA TX interrupts
------------------

PDMA TX interrupts are enabled by default when TSO v2 is active. The driver
requests the Ethernet interrupt named ``pdma`` and enables TX0_DONE/TX1_DONE
at FE + 0xa28. Missing IRQ names or request failures fall back to polling. A
deferred IRQ provider defers probe.

The hard IRQ acknowledges observed TX_DONE bits using W1C, masks both TX
interrupt sources, and schedules TX NAPI. NAPI recycles buffers and rearms
the IRQ after completing its work, checking for events latched while the
interrupt was masked. A 1 ms timer remains armed while buffers are pending,
so missing IRQ delivery or delayed descriptor writeback cannot strand the
last transmission. The polling-only path retains its 100 us interval.
Shutdown masks and synchronizes the IRQ before disabling NAPI or resetting
the dedicated TDMA engine. Restart reenables the IRQ after NAPI is ready.

After boot, check registration and record counters before and after traffic::

  dmesg | grep 'PDMA TX IRQ'
  grep airoha-pdma /proc/interrupts
  ethtool -S eth0 | grep pdma_

Run sustained and short TCP tests in both directions, then check that PDMA
CPU/DMA indices converge and BQL inflight bytes return to zero. Repeat
interface stop/start while traffic is active.

The ethtool counters are shared by all GDM interfaces:

* ``pdma_irq_mode`` is 1 when the IRQ was successfully requested. It does
  not establish IRQ delivery; ``pdma_irq_events`` counts handled IRQs.
* ``pdma_irq_tx0`` and ``pdma_irq_tx1`` count observed TX_DONE bits in the
  hard IRQ handler. Coalesced events are not individual packet counts.
* ``pdma_timer_fires`` counts timer callbacks which found pending buffers.
* ``pdma_irq_reclaimed`` counts descriptors reclaimed by NAPI scheduled by
  the hard IRQ. ``pdma_poll_reclaimed`` counts descriptors reclaimed by
  polling or the software status recheck after rearming. Attribution follows
  the NAPI scheduling source until completion; it is not per-packet timing.
  Synchronous shutdown draining is excluded from both counters.
* ``pdma_tx_packets`` counts skbs submitted to PDMA, including ordinary SG.
  ``pdma_gso_packets`` counts the subset submitted with GSO metadata.

IRQ delivery is established when ``pdma_irq_events`` and the corresponding
``/proc/interrupts`` count increase. Positive ``pdma_irq_reclaimed`` confirms
that IRQ-scheduled NAPI recycled descriptors. If these stay zero while
``pdma_poll_reclaimed`` grows, the guard is doing the recycling; successful
traffic alone does not validate the IRQ. Some polling reclamation can still
occur with a working IRQ due to delayed writeback or the status recheck.
