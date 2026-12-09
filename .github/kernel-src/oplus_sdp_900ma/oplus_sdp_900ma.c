// SPDX-License-Identifier: GPL-2.0-only
/*
 * oplus_sdp_900ma.c - allow 900 mA on a plain USB data port (SDP)
 *
 * Reproduces
 *
 *   commit 94dcf516 "charger: add sdp_900ma module parameter for USB SDP
 *                   input current"
 *   vendor/oplus/kernel/charger/oplus_charger.c
 *
 * without rebuilding oplus_chg.ko, and provides the same effect for the newer
 * OPLUS charger framework built as oplus_chg_v2.ko.
 *
 * ===========================================================================
 * V1 (oplus_chg.ko) - oplus_charger.c
 * ===========================================================================
 * The commit raises the limit inside oplus_chg_set_input_current_limit():
 *
 *     case POWER_SUPPLY_TYPE_USB:
 *             current_limit = chip->limits.input_current_usb_ma;   // 500
 *     +       if (sdp_900ma)
 *     +               current_limit = max(current_limit, 900);
 *             break;
 *
 * and that 500 is loaded from the device tree at oplus_charger.c:5317:
 *
 *     of_property_read_u32(node, "qcom,input_current_usb_ma",
 *                          &chip->limits.input_current_usb_ma);
 *
 * so raising the property to 900 makes the vendor driver compute 900 on its
 * own, with every camera / LED / calling / cool-down / sale-mode / aging /
 * force_input_current_ma clamp still applied.  The AICL ladder in
 * oplus_battery_sm8550.c then settles on the 1000 mA step.
 *
 * ===========================================================================
 * V2 (oplus_chg_v2.ko) - v2/oplus_chg_wired.c
 * ===========================================================================
 * V2 does not read qcom,input_current_usb_ma at all.  It derives the input
 * current from a mode-indexed power table, v2/oplus_chg_wired.c:
 *
 *     icl_ma = spec->input_power_mw[chip->chg_mode] * 1000 / chip->vbus_set_mv;
 *
 * with OPLUS_WIRED_CHG_MODE_SDP == 1 (v2/include/oplus_chg_wired.h) and
 * vbus_set_mv == OPLUS_CHG_VBUS_5V == 5000 for an SDP.  On this platform the
 * device tree supplies
 *
 *     oplus_spec,input-power-mw = <
 *             2500    // OPLUS_WIRED_CHG_MODE_UNKNOWN
 *             2500    // OPLUS_WIRED_CHG_MODE_SDP
 *             7500    // OPLUS_WIRED_CHG_MODE_CDP
 *             ... >;
 *
 * so 2500 * 1000 / 5000 = 500 mA.  Raising entry [1] to 4500 gives
 * 4500 * 1000 / 5000 = 900 mA - the same request the V1 side makes.
 *
 * Only entry [1] is changed.  UNKNOWN stays at 2500 (a mode that is not a
 * real port must not be promoted), and CDP/DCP/VOOC/QC/PD keep their own
 * budgets.
 *
 * ===========================================================================
 * Finding the nodes
 * ===========================================================================
 * Neither property is guaranteed to be in the compiled .dtb: on OPLUS sm8550
 * the charger configuration comes from device-tree overlays
 * (oplus-chg-22811.dtsi for V1, oplus-chg-23861.dtsi for V2, built as DTBOs).
 * Each property is therefore looked for across the whole tree and, if it is
 * absent, installed on the node the vendor driver will probe:
 *
 *   V1  qcom,input_current_usb_ma
 *         found by property, or
 *         added to the node with compatible "qcom,battery-charger"
 *         (the string in the vendor's own match table,
 *          oplus_battery_sm8550.c:14065)
 *
 *   V2  oplus_spec,input-power-mw
 *         found by property, or
 *         added to the node with compatible "oplus,wired"
 *         (v2 device tree: oplus_chg_wired: oplus,wired)
 *
 * Adding a missing property is safe in both cases: without it the vendor code
 * takes its own default, which is exactly the value being replaced -
 * OPCHG_INPUT_CURRENT_LIMIT_USB_MA (500, oplus_charger.h:310) for V1 and
 * default_config.input_power_mw[] (2500 for SDP, v2/oplus_chg_wired.c:232)
 * for V2.  Replacing a default is the same change as replacing a DT value.
 *
 * of_update_property() replaces an existing property or appends a missing one
 * under devtree_lock, so no if/else is needed.
 *
 * ===========================================================================
 * Ordering
 * ===========================================================================
 * early_initcall() runs after the DT is unflattened (of_core_init() is inside
 * driver_init()) and before of_platform_default_populate_init()
 * (arch_initcall_sync) creates the platform devices - and long before either
 * charger module is loaded from vendor_dlkm.  Every reader, built-in or module,
 * therefore sees the new values.
 *
 * ===========================================================================
 * Safety
 * ===========================================================================
 *   - only the two SDP-related properties are written.  DCP / CDP / PD / VOOC
 *     limits keep their own properties and table entries.
 *   - where a charger limit is present next to the SDP value it must be
 *     higher, otherwise the platform already gives SDP the full budget and
 *     nothing is touched.
 *   - nothing is written if the target node cannot be found; that is logged.
 *
 * ===========================================================================
 * Compatibility
 * ===========================================================================
 * Checked against drivers/of/{base,property}.c and include/linux/of.h in
 * v5.10, v5.15, v6.1, v6.6, v6.12 and android16-6.12:
 *
 *   struct property              identical layout in all of them
 *   of_find_compatible_node()    same prototype, exported in all
 *   of_find_node_with_property() same prototype, exported in all
 *   of_find_property()           same prototype
 *   of_property_read_u32()       same prototype
 *   of_update_property()         same prototype (not exported - this is =y)
 *   early_initcall(), __setup()  unchanged
 *
 * No kprobe, no pt_regs, no architecture-specific code, no struct offsets.
 *
 * ===========================================================================
 * Boot parameter
 * ===========================================================================
 *     oplus_sdp_900ma=0      disable, leave the device tree untouched
 *     oplus_sdp_900ma=1      enabled (default)
 */

/*
 * Tag on every line this file prints.  It is set before the includes by
 * convention (printk.h only supplies a default under #ifndef, and pr_*()
 * expand at the use site, so the position is not strictly required - this is
 * simply where it belongs and where reviewers look for it).
 *
 * One unbroken token, so a single filter finds everything regardless of where
 * the log ended up:
 *
 *     dmesg | grep -i sdp900ma
 *     logcat -s sdp900ma
 *     grep sdp900ma /sys/fs/pstore/console-ramoops*   (if dmesg scrolled)
 *
 * A missing prefix is usually the first symptom of "the patch did nothing":
 * no line with this tag means the initcall did not run at all, which points at
 * the build (CONFIG_OPLUS_SDP_900MA not enabled, or drivers/misc not rebuilt)
 * rather than at the device tree.
 */
#define pr_fmt(fmt) "sdp900ma: " fmt

/*
 * asm/byteorder.h, not linux/byteorder/generic.h: generic.h declares no
 * includes of its own and only works because linux/byteorder/little_endian.h
 * (reached through asm/byteorder.h) pulls in linux/types.h and linux/swab.h
 * first.  Using it directly gives "unknown type name 'u16'" on every arch.
 */
#include <asm/byteorder.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>	/* MODULE_LICENSE / MODULE_DESCRIPTION */
#include <linux/of.h>
#include <linux/string.h>
#include <linux/types.h>

/* V1: OPLUS_CHG framework */
#define V1_PROP_SDP	"qcom,input_current_usb_ma"
#define V1_PROP_CHG	"qcom,input_current_charger_ma"
#define V1_COMPATIBLE	"qcom,battery-charger"
#define V1_SDP_MA	900		/* OPLUS_CHG_900_CHARGING_CURRENT */

/* V2: OPLUS_CHG_V2 framework, v2/oplus_chg_wired.c */
#define V2_PROP_POWER	"oplus_spec,input-power-mw"
#define V2_COMPATIBLE	"oplus,wired"
#define V2_MODE_SDP	1		/* OPLUS_WIRED_CHG_MODE_SDP */
#define V2_VBUS_5V_MV	5000		/* OPLUS_CHG_VBUS_5V */
#define V2_SDP_MW	(V1_SDP_MA * V2_VBUS_5V_MV / 1000)	/* 4500 */
#define V2_SDP_MW_FLOOR	2500		/* stock value, must be below target */

/*
 * Enabled unless the cmdline says otherwise.  A plain bool would start out
 * false and stay false when nobody passes oplus_sdp_900ma=, which is exactly
 * how this is meant to be used - built in and forgotten.  __setup() cannot
 * carry that default by itself.
 *
 * NOT __initdata: sdp900ma_show() reads it from /proc long after
 * free_initmem() has returned this section to the page allocator.  That is a
 * section mismatch, and modpost errors out on it (not a warning):
 *
 *     section mismatch in reference: sdp900ma_show (.text) ->
 *         oplus_sdp_900ma (.init.data)
 */
static bool oplus_sdp_900ma = true;

/*
 * Property storage.  These must outlive this initcall: the device tree keeps
 * pointing at them for the rest of the boot.
 */
static struct property v1_prop;
static __be32 v1_prop_value;

static struct property v2_prop;
static __be32 v2_prop_value[32];	/* largest input-power-mw seen */

static int __init oplus_sdp_900ma_setup(char *str)
{
	oplus_sdp_900ma = !(str && str[0] == '0');
	return 1;
}
__setup("oplus_sdp_900ma=", oplus_sdp_900ma_setup);

/* ------------------------------------------------------------------------
 * helpers
 * ------------------------------------------------------------------------ */

/*
 * Node selection.
 *
 * The first version of this patch was proven on a device by matching the
 * vendor driver's own compatible string:
 *
 *     for_each_compatible_node(np, NULL, "qcom,battery-charger")
 *
 * That is the node oplus_chg.ko binds to (oplus_battery_sm8550.c:14065), so
 * it is the only node whose value that driver ever reads.  A later refactor
 * searched by property name first, and that was a mistake: the name can appear
 * on a child or on a helper node, and of_find_node_with_property() returns
 * whichever comes first in tree order - updating that one changes nothing the
 * driver ever looks at.  Both frameworks now walk by compatible string and
 * update every match.
 */

static int __init replace_prop(struct device_node *np, struct property *prop,
			       const char *name, void *value, int len)
{
	memset(prop, 0, sizeof(*prop));
	prop->name = (char *)name;
	prop->length = len;
	prop->value = value;

	return of_update_property(np, prop);
}

/* ------------------------------------------------------------------------
 * V1: qcom,input_current_usb_ma = <900>
 *
 * Walks every "qcom,battery-charger" node and updates the SDP limit on each.
 * A node is skipped when the tree already gives SDP as much as a real charger
 * (nothing to fix) or when it is already at 900 or above (idempotent).
 * ------------------------------------------------------------------------ */
static int __init fix_v1_node(struct device_node *np)
{
	u32 usb_ma = 0, chg_ma = 0, after = 0;
	bool had;
	int rc;

	had = of_find_property(np, V1_PROP_SDP, NULL) != NULL;

	if (of_property_read_u32(np, V1_PROP_SDP, &usb_ma))
		usb_ma = 0;
	if (of_property_read_u32(np, V1_PROP_CHG, &chg_ma))
		chg_ma = 0;

	if (chg_ma && usb_ma >= chg_ma) {
		pr_notice("V1 %pOF: skipped, SDP limit %u >= charger limit %u mA\n",
			  np, usb_ma, chg_ma);
		return 0;
	}
	if (usb_ma >= V1_SDP_MA) {
		pr_notice("V1 %pOF: skipped, already %u mA\n", np, usb_ma);
		return 0;
	}

	v1_prop_value = cpu_to_be32(V1_SDP_MA);
	rc = replace_prop(np, &v1_prop, V1_PROP_SDP, &v1_prop_value,
			  sizeof(v1_prop_value));
	if (rc) {
		pr_err("V1 %pOF: FAILED to set %s, of_update_property rc=%d\n",
		       np, V1_PROP_SDP, rc);
		return rc;
	}

	rc = of_property_read_u32(np, V1_PROP_SDP, &after);
	if (rc || after != V1_SDP_MA) {
		pr_err("V1 %pOF: FAILED readback, got %u (rc=%d), wanted %u\n",
		       np, after, rc, V1_SDP_MA);
		return -EIO;
	}

	if (had)
		pr_warn("V1 %pOF: %s %u -> %u mA%s\n", np, V1_PROP_SDP,
			usb_ma, after,
			chg_ma ? "" : " (no charger limit on this node)");
	else
		pr_warn("V1 %pOF: %s was absent, added as %u mA\n", np,
			V1_PROP_SDP, after);

	return 1;
}

static int __init fix_v1(void)
{
	struct device_node *np;
	int nodes = 0, changed = 0;

	for_each_compatible_node(np, NULL, V1_COMPATIBLE) {
		nodes++;
		if (fix_v1_node(np) > 0)
			changed++;
	}

	if (nodes) {
		pr_notice("V1: %d node(s) with \"%s\", %d updated\n",
			  nodes, V1_COMPATIBLE, changed);
		return changed;
	}

	/*
	 * Some trees carry the limits on a node without that compatible string
	 * (a sub-node, or an older layout).  Fall back to the property walk so
	 * a tree this driver has not seen still gets fixed.
	 */
	for_each_node_with_property(np, V1_PROP_SDP) {
		nodes++;
		if (fix_v1_node(np) > 0)
			changed++;
		of_node_put(np);
	}

	if (nodes) {
		pr_warn("V1: %d node(s) found by property only (no \"%s\"), %d updated\n",
			nodes, V1_COMPATIBLE, changed);
		return changed;
	}

	pr_info("V1: no \"%s\" node and no %s property (framework not present?)\n",
		V1_COMPATIBLE, V1_PROP_SDP);
	return -ENODEV;
}

/* ------------------------------------------------------------------------
 * V2: oplus_spec,input-power-mw[SDP] = 4500 mW
 *
 * A flat array indexed by OPLUS_WIRED_CHG_MODE_*, so only entry [1] changes.
 * Index 0 (UNKNOWN) and every real charger mode keep their budget.  The array
 * is copied whole, so a device tree that supplies fewer than 9 entries - this
 * platform supplies 7 - keeps its length and its remaining entries.
 * ------------------------------------------------------------------------ */
#define V2_MAX_WORDS	32
#ifndef V2_MODES
#define V2_MODES	9		/* OPLUS_WIRED_CHG_MODE_MAX */
#endif

static int __init fix_v2_node(struct device_node *np)
{
	struct property *pp;
	u32 after = 0;
	int words, rc;

	pp = of_find_property(np, V2_PROP_POWER, NULL);
	if (pp) {
		words = pp->length / sizeof(u32);
		if (words <= V2_MODE_SDP) {
			pr_err("V2 %pOF: %s has only %d entries, no SDP slot - skipped\n",
			       np, V2_PROP_POWER, words);
			return 0;
		}
		if (words > V2_MAX_WORDS) {
			pr_err("V2 %pOF: %s has %d entries (max %d) - skipped\n",
			       np, V2_PROP_POWER, words, V2_MAX_WORDS);
			return 0;
		}

		/* keep the length the overlay gave it; touch only the SDP slot */
		memcpy(v2_prop_value, pp->value, pp->length);
		if (v2_prop_value[V2_MODE_SDP] != cpu_to_be32(V2_SDP_MW_FLOOR)) {
			pr_notice("V2 %pOF: skipped, %s[%d] is already %u mW\n",
				  np, V2_PROP_POWER, V2_MODE_SDP,
				  be32_to_cpu(v2_prop_value[V2_MODE_SDP]));
			return 0;
		}

		v2_prop_value[V2_MODE_SDP] = cpu_to_be32(V2_SDP_MW);
		rc = replace_prop(np, &v2_prop, V2_PROP_POWER, v2_prop_value,
				  pp->length);
	} else {
		/*
		 * Absent.  Publish the whole table, not just the first two
		 * entries: a short property would be accepted at parse time
		 * and then replaced wholesale by default_config.
		 */
		static const u32 full_default[V2_MODES] = {
			V2_SDP_MW_FLOOR, V2_SDP_MW, 7500, 10000, 18000, 18000,
			18000, 36000, 36000
		};

		for (words = 0; words < V2_MODES; words++)
			v2_prop_value[words] = cpu_to_be32(full_default[words]);

		rc = replace_prop(np, &v2_prop, V2_PROP_POWER, v2_prop_value,
				  V2_MODES * sizeof(u32));
	}

	if (rc) {
		pr_err("V2 %pOF: FAILED to set %s, of_update_property rc=%d\n",
		       np, V2_PROP_POWER, rc);
		return rc;
	}

	if (of_property_read_u32_index(np, V2_PROP_POWER, V2_MODE_SDP, &after)) {
		pr_err("V2 %pOF: FAILED readback of %s[%d]\n",
		       np, V2_PROP_POWER, V2_MODE_SDP);
		return -EIO;
	}

	pr_warn("V2 %pOF: %s[%d] %u -> %u mW, i.e. %u mA at %d mV\n", np,
		V2_PROP_POWER, V2_MODE_SDP, V2_SDP_MW_FLOOR, after,
		after * 1000 / V2_VBUS_5V_MV, V2_VBUS_5V_MV);

	return 1;
}

static int __init fix_v2(void)
{
	struct device_node *np;
	int nodes = 0, changed = 0;

	for_each_compatible_node(np, NULL, V2_COMPATIBLE) {
		nodes++;
		if (fix_v2_node(np) > 0)
			changed++;
	}

	if (nodes) {
		pr_notice("V2: %d node(s) with \"%s\", %d updated\n",
			  nodes, V2_COMPATIBLE, changed);
		return changed;
	}

	for_each_node_with_property(np, V2_PROP_POWER) {
		nodes++;
		if (fix_v2_node(np) > 0)
			changed++;
		of_node_put(np);
	}

	if (nodes) {
		pr_warn("V2: %d node(s) found by property only (no \"%s\"), %d updated\n",
			nodes, V2_COMPATIBLE, changed);
		return changed;
	}

	pr_info("V2: no \"%s\" node and no %s property (framework not present?)\n",
		V2_COMPATIBLE, V2_PROP_POWER);
	return -ENODEV;
}

/* lcs: /proc/sdp900ma intentionally omitted to avoid world-readable custom-kernel procfs fingerprint.
 * Verify via dmesg | grep sdp900ma or /sys/firmware/devicetree/base/.../qcom,input_current_usb_ma. */

static int __init oplus_sdp_900ma_init(void)
{
	int rc1, rc2;

	/*
	 * One unconditional line, so "did this run at all?" is answerable with
	 * a single grep of the boot log.  It is pr_warn() rather than
	 * pr_info() so it also survives `loglevel=3 quiet` style bootargs and
	 * a raised console loglevel - this line is the one you need when the
	 * patch appears not to work.
	 */
	pr_warn("init: %s, SDP target %d mA\n",
		oplus_sdp_900ma ? "enabled" : "disabled by oplus_sdp_900ma=0",
		V1_SDP_MA);

	if (!oplus_sdp_900ma)
		return 0;

	rc1 = fix_v1();
	rc2 = fix_v2();

	/*
	 * A device only needs one of the two frameworks, so "V2 not present"
	 * on a V1 device is not a failure.  It is a failure only when neither
	 * was found, which means this tree does not have an OPLUS charger node
	 * at all - then nothing can work and that must be loud.
	 */
	if (rc1 == -ENODEV && rc2 == -ENODEV)
		pr_err("neither charger node found - nothing was changed\n");
	else
		pr_warn("done: V1 %s, V2 %s\n",
			rc1 > 0 ? "updated" : (rc1 == 0 ? "nothing to do" : "absent"),
			rc2 > 0 ? "updated" : (rc2 == 0 ? "nothing to do" : "absent"));

	return 0;
}

early_initcall(oplus_sdp_900ma_init);

MODULE_DESCRIPTION("Allow 900 mA input current on SDP (OPLUS V1 and V2 charger)");
MODULE_LICENSE("GPL v2");
