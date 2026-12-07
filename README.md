# Ralink Ethernet Driver

Unified Linux Ethernet driver for legacy Ralink and MediaTek SoCs.

## Objectives

- Native switchdev support for integrated ESW and GSW switches.
- Standalone GMAC and integrated switch pass-through operation.
- Shared Ethernet, switch and packet processing architecture.
- Hardware flow offload using PPE v1 and v2.
- Hardware ACL and traffic control offload.
- Standard Linux networking interfaces and tools.
- Minimal CPU, memory and flash footprint.

## Development

Initial development targets the MT7620 SoC with its integrated
Gigabit Ethernet switch (GSW).

Support for earlier Ralink SoCs will follow.

## License

GPL-2.0-only
