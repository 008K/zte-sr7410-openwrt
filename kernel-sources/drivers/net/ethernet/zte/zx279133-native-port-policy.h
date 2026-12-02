/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZX279133_NATIVE_PORT_POLICY_H
#define ZX279133_NATIVE_PORT_POLICY_H

#include <linux/errno.h>

#define ZX279133_NATIVE_SMACS 4
#define ZX279133_NATIVE_XMAC0_SLOT 4
#define ZX279133_NATIVE_PORTS 5
#define ZX279133_NATIVE_SLOT_MASK 0x1fU
#define ZX279133_NATIVE_LEGACY_MASK 0x0fU

enum zx279133_native_mac_kind {
	ZX279133_NATIVE_MAC_NONE,
	ZX279133_NATIVE_MAC_SMAC,
	ZX279133_NATIVE_MAC_XMAC,
};

/* This is a logical route declaration, not proof of a physical jack.
 * OEM getPort(0..5) returns 1..6. XMAC1/PPU6 belongs to the WAN owner.
 * Internal SPA permutations remain configurable; no jack order is inferred.
 */
static inline int
zx279133_native_route_slot(unsigned int kind, unsigned int index,
			   unsigned int ppu, unsigned int spa,
			   unsigned int *slot)
{
	unsigned int result;

	if (!slot)
		return -EINVAL;
	if (kind == ZX279133_NATIVE_MAC_SMAC) {
		if (index >= ZX279133_NATIVE_SMACS || ppu != index + 1 ||
		    spa < 1 || spa > ZX279133_NATIVE_SMACS)
			return -EINVAL;
		result = index;
	} else if (kind == ZX279133_NATIVE_MAC_XMAC) {
		if (index != 0 || ppu != 5 || spa != 5)
			return -EINVAL;
		result = ZX279133_NATIVE_XMAC0_SLOT;
	} else {
		return -EINVAL;
	}
	*slot = result;
	return 0;
}

/* The configured set is immutable after probe. Absent required owners are
 * never converted into optional ports simply because their PHY probe failed.
 */
static inline int
zx279133_native_required_ready(unsigned int required, unsigned int registered,
			       unsigned int connected)
{
	if (!required || ((required | registered | connected) &
			  ~ZX279133_NATIVE_SLOT_MASK) ||
	    (registered & ~required) || (connected & ~registered))
		return -EINVAL;
	return (registered & required) == required &&
	       (connected & required) == required ? 0 : -EAGAIN;
}

#endif
