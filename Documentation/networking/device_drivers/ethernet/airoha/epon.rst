.. SPDX-License-Identifier: GPL-2.0-only

Airoha and EcoNet EPON
=====================

Modes and hardware generations
------------------------------

The shared MAC implements IEEE MPCP registration, per-link administration,
channel retirement, REPORT thresholds and downstream triple churning.
EN751221, EN751627, EN7528, EN7523 and AN7552 use the eight-link 1G path.
EN7580, AN7581 and AN7583 support 32 links and these line profiles:

================== ============== ==============
Profile            Downstream     Upstream
================== ============== ==============
EPON               1.25 Gbit/s    1.25 Gbit/s
XEPON asymmetric   10.3125 Gbit/s 1.25 Gbit/s
XEPON symmetric    10.3125 Gbit/s 10.3125 Gbit/s
================== ============== ==============

Available modes remain the intersection of the MAC, PHY and optical
frontend capabilities. SoCs with a 1G optical PHY do not advertise XEPON.

EN7580 selects WAN mode 8 for 1G EPON; AN7581 and AN7583 select mode 1.
The two XEPON profiles select WAN modes 6 and 7, respectively. The
AN7581/AN7583 IEEE MAC has a different register layout from EN7580,
including the key and REPORT command fields. These layouts share the
registration state machine, with register translation at the MMIO boundary.

Each PHY uses its SoC's PMA sequences from the vendor SDK, with separate
profiles for the three rates. The digital resource includes the XEPON PCS
at offset 0x1000 and therefore occupies 0x2000 bytes. ANA and PMA resources
remain separate. TX requests remain gated by receiver readiness and LOS.

Data and OAM
------------

Local link IDs start at one and remain stable when an OLT changes the wire
LLID. Hardware channels start at zero. The 10G Frame Engine path opens
TX/HWF channels and QDMA queues when a link registers and closes them
before retirement. EN7580 uses the modern QDMA OAM descriptor path.

The in-kernel OAM engine supports IEEE discovery and a subset of CTC 2.0:
LOID authentication, triple churning, REPORT DBA and basic UNI variables.
Unsupported variable operations receive error responses. This does not
implement the complete CTC management suite, DPoE or MACsec. Churning
loads one 24-bit key per index for EPON and three for XEPON, and returns
the same inactive key when the OLT retries a request.

Validation
----------

Run the host regression suite from the kernel checkout::

    python3 tools/testing/airoha/epon.py --sanitize

It extracts the driver and OAM functions and substitutes MMIO completion,
workqueues and network operations. Tests cover the register layouts,
profile selection, PCS reset and ready/LOS sources, LLID 31, registration
recovery, key mailboxes, REPORT banks and malformed OAM requests. These
checks and cross-compilation do not prove optical timing, board trims,
OLT interoperability, throughput or recovery on physical hardware.
