/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PMI8998_USBIN_H
#define PMI8998_USBIN_H

#define USBIN_APSD_STATUS	0x1307
#define USBIN_APSD_DONE		BIT(0)
#define USBIN_QC		BIT(1)
#define USBIN_RESULT_MASK	GENMASK(6, 0)
#define USBIN_SDP		BIT(0)
#define USBIN_OCP		BIT(1)
#define USBIN_CDP		BIT(2)
#define USBIN_DCP		BIT(3)
#define USBIN_FLOAT		BIT(4)
#define USBIN_TYPEC_STATUS	0x130b
#define USBIN_DFP		BIT(7)
#define USBIN_VBUS		BIT(6)
#define USBIN_VBUS_ERROR	BIT(5)
#define USBIN_DEBOUNCED		BIT(4)
#define USBIN_VCONN_OC		BIT(2)
#define USBIN_ATTACHED		BIT(0)
#define USBIN_LEGACY		BIT(3)
#define USBIN_NONCOMPLIANT	BIT(2)
#define USBIN_PLUGIN		BIT(4)
#define USBIN_FAULTS		GENMASK(3, 0)

struct pmi8998_usbin {
	u8 apsd[2];
	u8 cc[5];
	u8 rt;
};

static inline int pmi8998_read_usbin(struct regmap *map, struct pmi8998_usbin *in)
{
	int ret;

	ret = regmap_bulk_read(map, USBIN_APSD_STATUS, in->apsd, sizeof(in->apsd));
	if (ret)
		return ret;
	/* STATUS1..5 and USBIN_INT_RT_STS are contiguous. */
	ret = regmap_bulk_read(map, USBIN_TYPEC_STATUS, in->cc, sizeof(in->cc));
	if (ret)
		return ret;
	return regmap_bulk_read(map, 0x1310, &in->rt, sizeof(in->rt));
}

static inline int pmi8998_stable_usbin(struct regmap *map, struct pmi8998_usbin *in)
{
	struct pmi8998_usbin check;
	int ret;

	ret = pmi8998_read_usbin(map, in);
	if (ret)
		return ret;
	ret = pmi8998_read_usbin(map, &check);
	if (ret)
		return ret;
	return memcmp(in, &check, sizeof(check)) ? -EAGAIN : 0;
}

static inline bool pmi8998_sink_ready(const struct pmi8998_usbin *in)
{
	u8 mask = USBIN_VBUS | USBIN_DEBOUNCED | USBIN_ATTACHED;

	return (in->cc[3] & mask) == mask &&
		!(in->cc[3] & (USBIN_DFP | USBIN_VBUS_ERROR | USBIN_VCONN_OC)) &&
		!(in->cc[4] & USBIN_NONCOMPLIANT) &&
		(in->rt & (USBIN_PLUGIN | USBIN_FAULTS)) == USBIN_PLUGIN &&
		(in->apsd[0] & (USBIN_QC | USBIN_APSD_DONE)) == USBIN_APSD_DONE;
}

/* APSD alone cannot identify a PD contract or resolve a floating port. */
static inline int pmi8998_usb_type(const struct pmi8998_usbin *in)
{
	if (!pmi8998_sink_ready(in))
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;

	switch (in->apsd[1] & USBIN_RESULT_MASK) {
	case USBIN_SDP:
		return POWER_SUPPLY_USB_TYPE_SDP;
	case USBIN_CDP:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case USBIN_OCP:
	case USBIN_DCP:
		return POWER_SUPPLY_USB_TYPE_DCP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}
#endif
