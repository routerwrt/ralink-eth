# Ralink Ethernet Driver

Unified Linux Ethernet driver for legacy Ralink and MediaTek SoCs, integrating Ethernet, switching and hardware packet processing into a common driver architecture.

## Objectives

- Native switchdev support for integrated ESW and GSW switches.
- Standalone GMAC and integrated switch pass-through operation.
- Support for external switches through the Linux DSA framework.
- Shared Ethernet, switch and packet processing architecture.
- Hardware flow offload using PPE v1 and v2.
- Hardware ACL, traffic policing and rate limiting offload.
- Standard Linux networking interfaces and tools.
- Minimal CPU, memory and flash footprint.

## Supported SoCs

| SoC family | Switch architecture | PPE |
|---|---|---|
| RT2880 | Standalone GMAC / external switch | v1 |
| RT305x / RT3352 | ESW | v1, where available |
| RT3662 / RT3883 | GMAC / external switch | v1 |
| RT5350 | ESW | — |
| MT7620 | GSW | v2 |
| MT76x8 | ESW | — |

Hardware capabilities vary between SoCs and individual device configurations.

## Architecture

The driver provides a common Ethernet Frame Engine implementation with modular support for:

- PDMA and GMAC operation.
- Integrated ESW and GSW switch controllers.
- Hardware bridge forwarding, FDB management and VLAN filtering through switchdev.
- Hardware routing and NAT flow offload through PPE.
- Hardware packet classification through ACL engines.
- Per-port ingress policing and egress rate limiting.

Hardware-specific functionality is selected according to the capabilities of the SoC.

## Configuration

Integrated switch ports are exposed as independent Linux network interfaces.

The driver uses standard Linux networking frameworks and tools, including `ip`, `bridge`, `ethtool`, `tc` and `nft`.

Hardware acceleration is integrated into the existing Linux networking infrastructure without requiring proprietary configuration interfaces or userspace utilities.

## Development

Development covers the legacy Ralink and MediaTek SoC families, with an emphasis on hardware acceleration, resource efficiency and standard Linux networking integration.

Hardware support and offload capabilities are being progressively validated across individual SoCs and device configurations.

## License

GPL-2.0-only.
