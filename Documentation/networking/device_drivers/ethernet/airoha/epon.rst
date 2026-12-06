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

EN7580, AN7581 and AN7583 select WAN mode 8 (XEPON 1G/1G) for 1G EPON.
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
TX/RX/HWF channels and QDMA queues when a link registers and closes them
before retirement (retiring all 32 channels on 10G SoCs, 8 on 1G SoCs).
EN7580 uses the modern QDMA OAM descriptor path.

The in-kernel OAM engine owns the control plane by default, supporting
IEEE 802.3ah passive discovery, keepalive, 10 pps TX rate limiting, Dying
Gasp and China Telecom (CTC 0x01/0x13/0x20/0x21/0x30): LOID authentication,
triple churning, REPORT DBA, optical diagnostics, FEC and UNI admin control.
Unsupported variable operations receive error responses. Churning loads one
24-bit key per index for EPON and three for XEPON, and returns the same
inactive key when the OLT retries a request. Userspace configures parameters
and inspects status via netlink/sysfs.

Validation
----------

Cross-compilation covers net/xpon, the Airoha Ethernet/MAC drivers and the
1G/10G PHY backends. Physical OLT validation should exercise registration,
optical polarity, LLID reassignment, churning, DBA REPORT sets, FEC and
recovery on target hardware.
