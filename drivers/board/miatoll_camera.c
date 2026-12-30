/*
 * Cameras on miatoll (Xiaomi Redmi Note 9 Pro / joyeuse, Qualcomm SM7125 / atoll).
 *
 * Every address, pin, regulator, clock offset and PHY table comes from the phone's own device tree
 * (backups/live.dts), Xiaomi/LineageOS's atoll kernel (camcc-atoll.c, gcc-atoll.c, pinctrl-atoll.c,
 * cam_csiphy_1_2_2_hwreg.h, cam_vfe_lite17x.h, cam_ife_csid_lite17x.h, refgen.c), and the vendor's
 * sensor module files (converted to RWCTAB02 in firmware/miatoll/fw/camera-*.tab by camsensor.py).
 *
 * Unlike SM7325 (redwood, which uses a PM8008i over I2C), joyeuse has PM8008 disabled and drives
 * its sensor rails through fixed GPIO-switched LDOs (TLMM GPIOs across west/north/south tiles and
 * PM6150L SPMI GPIOs on slave 4, 0x4c0..0x4cb) plus RPMh VRM rails (ldoa13 1.8 V VIO, ldoa4 0.9 V
 * and ldoc3 1.2 V for CSIPHY, and parent rails bobc1/smpa5/smpc8). Its camera clock controller uses
 * Fabia PLLs (PLL0 600 MHz, PLL3 1080 MHz), CSIPHY v1.2.2 at 0xac65000 (0x1000 stride), CSID-lite170
 * at 0xacc8000, VFE-lite170 at 0xacc4000, and SMMU IFE streams 0x820/0x840/0x860 (avoiding display's
 * 0x800/0x801).
 *
 * Exposes the exact /dev/darwin-camera ABI (include/board/camera.h) so userland (libdarwin-capture.dylib,
 * camera_device.c, camera_isp.c, camera_test, camraw.py) works unchanged.
 *
 * Boot arguments:
 *   cam=1   read-only look: GCC/CamCC clocks, TLMM pins, PM6150L SPMI GPIOs, Refgen, RPMh, SMMU
 *   cam=2   power up sensor(s), read chip ID(s), power down (all sensors if cam_sensor= unset)
 *   cam=3   CSID-lite170 TPG -> RDI0 -> IFE-lite170 -> RAM (captured via loader_recording)
 *   cam=4   real sensor -> CSIPHY v1.2.2 -> CSID-lite170 -> IFE-lite170 -> RAM
 *   cam=5   live /dev/darwin-camera for Darwin's cameracaptured (back wide + front selfie + DW9800 AF)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/audio.h>
#include <sys/board/camera.h>
#include <sys/board/input.h>

#include "kernel.h"
#include "smmu.h"
#include "cache.h"
#include "board.h"
#include "log.h"
#include "miatoll.h"

static uint32_t level;
static bool broken, leaving;

DARWIN_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"
#include "spmi.h"
#include "cmd_db.h"
#include "rpmh.h"

#define wait_ms(ms)             darwin_wait_ms((ms), leaving)

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		say("camera: %s: nothing more is written in this run\n", why);
	}
}

/* ---- multi-tile TLMM (SM7125 / atoll: pinctrl-atoll.c) ---------------------------------------------- */

#define TLMM_WEST_PHYS          0x03500000UL
#define TLMM_NORTH_PHYS         0x03900000UL
#define TLMM_SOUTH_PHYS         0x03d00000UL
#define TLMM_TILE_SIZE          0x00080000UL    /* covers GPIO 0..127 in each tile */

#define CFG_PULL_NONE           0u
#define CFG_PULL_DOWN           1u
#define CFG_PULL_UP             3u
#define CFG_FUNCTION(n)         ((uint32_t)(n) << 2)
#define CFG_DRIVE_MA(ma)        ((((uint32_t)(ma) / 2) - 1) << 6)
#define CFG_OUTPUT              (1u << 9)

static vm_offset_t tlmm_west, tlmm_north, tlmm_south;

static vm_offset_t
gpio_base(unsigned pin)
{
	switch (pin) {
	case 13: case 14: case 15: case 16:
	case 17: case 18: case 19: case 20:
	case 23: case 24: case 25: case 27: case 28: case 30:
		return tlmm_south;
	case 29: case 32: case 42: case 43: case 72:
		return tlmm_north;
	case 117:
		return tlmm_west;
	default:
		return 0;
	}
}

static inline vm_offset_t
gpio_cfg_reg(unsigned pin)
{
	return gpio_base(pin) + 0x1000UL * pin;
}

static inline vm_offset_t
gpio_io_reg(unsigned pin)
{
	return gpio_base(pin) + 0x1000UL * pin + 4;
}

static void
show_pin(unsigned pin, const char *what)
{
	vm_offset_t base = gpio_base(pin);

	if (base == 0) {
		say("camera: gpio%u (%s): tile unknown\n", pin, what);
		return;
	}
	uint32_t cfg = rd(base + 0x1000UL * pin), io = rd(base + 0x1000UL * pin + 4);

	say("camera: gpio%u (%s): func %u, pull %u, %u mA, %s, reads %u\n", pin, what, (cfg >> 2) & 15, cfg & 3,
	    (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
}

/* ---- bit-banged I2C over multi-tile TLMM ------------------------------------------------------------ */

struct cci_i2c {
	const char *    name;
	unsigned        sda, scl;
	uint32_t        found_cfg[2], found_io[2];
};
static struct cci_i2c cci_bus;

static inline void
i2c_half_bit(void)
{
	spin_us(5);                     /* <= 100 kHz */
}

static inline void
i2c_line(unsigned pin, bool high)
{
	wr(gpio_io_reg(pin), 0);
	wr(gpio_cfg_reg(pin), CFG_PULL_UP | (high ? 0 : CFG_OUTPUT));
}

static inline bool
i2c_level(unsigned pin)
{
	return (rd(gpio_io_reg(pin)) & 1) != 0;
}

static void
i2c_start(const struct cci_i2c *b)
{
	i2c_line(b->sda, true);
	i2c_line(b->scl, true);
	i2c_half_bit();
	i2c_line(b->sda, false);
	i2c_half_bit();
	i2c_line(b->scl, false);
	i2c_half_bit();
}

static void
i2c_stop(const struct cci_i2c *b)
{
	i2c_line(b->sda, false);
	i2c_half_bit();
	i2c_line(b->scl, true);
	i2c_half_bit();
	i2c_line(b->sda, true);
	i2c_half_bit();
}

static bool
i2c_bit(const struct cci_i2c *b, bool out)
{
	bool in;

	i2c_line(b->sda, out);
	i2c_half_bit();
	i2c_line(b->scl, true);
	for (unsigned stretched = 0; !i2c_level(b->scl) && stretched < 100; stretched++) {
		i2c_half_bit();
	}
	i2c_half_bit();
	in = i2c_level(b->sda);
	i2c_line(b->scl, false);
	return in;
}

static bool
i2c_write_byte(const struct cci_i2c *b, uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		(void)i2c_bit(b, (byte >> bit) & 1);
	}
	return !i2c_bit(b, true);
}

static uint8_t
i2c_read_byte(const struct cci_i2c *b, bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(b, true));
	}
	(void)i2c_bit(b, !more);
	return byte;
}

static void
bus_give_back(const struct cci_i2c *b)
{
	wr(gpio_io_reg(b->sda), b->found_io[0] & 2);
	wr(gpio_io_reg(b->scl), b->found_io[1] & 2);
	wr(gpio_cfg_reg(b->sda), b->found_cfg[0]);
	wr(gpio_cfg_reg(b->scl), b->found_cfg[1]);
}

static bool
bus_take(struct cci_i2c *b)
{
	b->found_cfg[0] = rd(gpio_cfg_reg(b->sda));
	b->found_cfg[1] = rd(gpio_cfg_reg(b->scl));
	b->found_io[0] = rd(gpio_io_reg(b->sda));
	b->found_io[1] = rd(gpio_io_reg(b->scl));
	i2c_line(b->sda, true);
	i2c_line(b->scl, true);
	i2c_half_bit();
	if (i2c_level(b->sda) && i2c_level(b->scl)) {
		return true;
	}
	/* unwedge a device holding SDA low */
	for (unsigned clocks = 1; i2c_level(b->scl) && !i2c_level(b->sda) && clocks <= 9; clocks++) {
		i2c_line(b->scl, false);
		i2c_half_bit();
		i2c_line(b->scl, true);
		i2c_half_bit();
		if (i2c_level(b->sda)) {
			i2c_stop(b);
			if (i2c_level(b->scl) && i2c_level(b->sda)) {
				say("camera: %s unwedged after %u clock(s)\n", b->name, clocks);
				return true;
			}
			break;
		}
	}
	bus_give_back(b);
	say("camera: %s not at rest (gpio%u=%u, gpio%u=%u)\n", b->name, b->sda, i2c_level(b->sda), b->scl, i2c_level(b->scl));
	return false;
}

static bool
i2c_transfer(struct cci_i2c *b, uint8_t address, const uint8_t *out, unsigned out_count, uint8_t *in, unsigned in_count)
{
	bool answered;

	if (!bus_take(b)) {
		return false;
	}
	i2c_start(b);
	answered = i2c_write_byte(b, (uint8_t)(address << 1));
	for (unsigned i = 0; answered && i < out_count; i++) {
		answered = i2c_write_byte(b, out[i]);
	}
	if (answered && in_count != 0) {
		i2c_start(b);
		answered = i2c_write_byte(b, (uint8_t)(address << 1 | 1));
		for (unsigned i = 0; answered && i < in_count; i++) {
			in[i] = i2c_read_byte(b, i + 1 < in_count);
		}
	}
	i2c_stop(b);
	bus_give_back(b);
	return answered;
}

/* ---- PM6150L SPMI GPIOs (slave 4, pinctrl@c000: 0x4c0 = GPIO1 .. 0x4cb = GPIO12) ------------------- */

#define PGPIO_TYPE              0x04
#define PGPIO_SUBTYPE           0x05
#define PGPIO_RT_STS            0x10
#define PGPIO_MODE_CTL          0x40    /* [1:0] 1 = output */
#define PGPIO_DIG_VIN_CTL       0x41    /* [2:0] 0 = VIN0 */
#define PGPIO_DIG_PULL_CTL      0x42    /* [2:0] 5 = no pull */
#define PGPIO_OUT_SOURCE_CTL    0x44    /* [7] level (1 = high), [3:0] func 0 = normal */
#define PGPIO_EN_CTL            0x46    /* [7] enabled */

static const uint8_t pgpio_which[5] = {
	PGPIO_DIG_VIN_CTL, PGPIO_DIG_PULL_CTL, PGPIO_MODE_CTL, PGPIO_OUT_SOURCE_CTL, PGPIO_EN_CTL,
};

struct pmic_gpio {
	uint16_t        id;
	const char *    name;
	uint16_t        channel;
	bool            found, writable, switched;
	vm_offset_t     write_addr;
	uint8_t         saved[5];
};

/* All PM6150L camera regulator GPIOs from backups/live.dts */
enum {
	PG_VANA_AUX = 0,        /* PM6150L GPIO 4  (0x4c3): gpio-vana (CAM_AVDD) for front/ultra */
	PG_WIDE_AFVDD,          /* PM6150L GPIO 6  (0x4c5): wide_ldo_afvdd_regulator 2.8V */
	PG_ULTRA_AVDD,          /* PM6150L GPIO 8  (0x4c7): ultra_ldo_avdd_regulator 2.8V */
	PG_WIDE_AVDD1,          /* PM6150L GPIO 9  (0x4c8): wide_ldo_avdd1_regulator 2.8V */
	PG_WIDE_AVDD2,          /* PM6150L GPIO 12 (0x4cb): wide_ldo_avdd2_regulator 1.8V */
	PG_COUNT
};

static struct pmic_gpio pgpios[PG_COUNT] = {
	[PG_VANA_AUX]   = { .id = 0x4c3, .name = "PM6150L GPIO4 (cam_avdd)" },
	[PG_WIDE_AFVDD] = { .id = 0x4c5, .name = "PM6150L GPIO6 (wide_afvdd)" },
	[PG_ULTRA_AVDD] = { .id = 0x4c7, .name = "PM6150L GPIO8 (ultra_avdd)" },
	[PG_WIDE_AVDD1] = { .id = 0x4c8, .name = "PM6150L GPIO9 (wide_avdd1)" },
	[PG_WIDE_AVDD2] = { .id = 0x4cb, .name = "PM6150L GPIO12 (wide_avdd2)" },
};

static struct darwin_spmi arb;

static void
spmi_lock(void)
{
	if (!leaving) {
		darwin_spmi_lock();
	}
}

static void
spmi_unlock(void)
{
	if (!leaving) {
		darwin_spmi_unlock();
	}
}

static const char *
pgpio_read(struct pmic_gpio *g, uint8_t reg, uint8_t *value)
{
	const char *problem = "no channel";

	for (int tries = 0; g->found && tries < 3; tries++) {
		spmi_lock();
		problem = darwin_spmi_read(darwin_spmi_observer(&arb, g->channel), reg, value, 1);
		spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static bool
pgpio_read_all(struct pmic_gpio *g, uint8_t regs[5])
{
	for (int i = 0; i < 5; i++) {
		if (pgpio_read(g, pgpio_which[i], &regs[i]) != NULL) {
			return false;
		}
	}
	return true;
}

static bool
pgpio_put(struct pmic_gpio *g, uint8_t reg, uint8_t value, bool force)
{
	const char *problem = NULL;
	uint8_t back = 0xff;

	if ((broken && !force) || !g->writable || g->write_addr == 0 ||
	    (reg != PGPIO_MODE_CTL && reg != PGPIO_DIG_VIN_CTL && reg != PGPIO_DIG_PULL_CTL &&
	    reg != PGPIO_OUT_SOURCE_CTL && reg != PGPIO_EN_CTL)) {
		give_up("an unpermitted PMIC GPIO write");
		return false;
	}
	if (SPMI_ID_OF(darwin_spmi_channel_map(&arb, g->channel)) != g->id) {
		give_up("SPMI channel no longer matches PM6150L camera GPIO");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		spmi_lock();
		problem = darwin_spmi_write(g->write_addr, reg, value);
		spmi_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	if (problem != NULL || (problem = pgpio_read(g, reg, &back)) != NULL || back != value) {
		say("camera: %s 0x%02x <- 0x%02x: %s (reads 0x%02x)\n", g->name, reg, value,
		    problem ? problem : "does not read back", back);
		if (!force) {
			give_up("a PM6150L GPIO write failed");
		}
		return false;
	}
	return true;
}

static void
pgpios_find(void)
{
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t map = darwin_spmi_channel_map(&arb, n);

		if (map == 0) {
			continue;
		}
		uint16_t id = (uint16_t)SPMI_ID_OF(map);

		for (unsigned i = 0; i < PG_COUNT; i++) {
			if (pgpios[i].id != id) {
				continue;
			}
			uint32_t owner = darwin_spmi_channel_owner(&arb, n);

			if (!pgpios[i].found || owner == arb.system) {
				pgpios[i].found = true;
				pgpios[i].channel = (uint16_t)n;
				pgpios[i].writable = owner == arb.system;
			}
		}
	}
	for (unsigned i = 0; i < PG_COUNT; i++) {
		if (pgpios[i].found && pgpios[i].writable) {
			pgpios[i].write_addr = darwin_spmi_map_write(&arb, pgpios[i].channel);
		}
	}
}

static bool
pgpio_on(unsigned idx, unsigned ramp_us)
{
	struct pmic_gpio *g = &pgpios[idx];
	uint8_t regs[5];

	if (idx >= PG_COUNT || !g->found || !g->writable) {
		say("camera: %s: not found or not writable (found=%u writable=%u)\n",
		    idx < PG_COUNT ? g->name : "?", idx < PG_COUNT ? g->found : 0, idx < PG_COUNT ? g->writable : 0);
		give_up("a PM6150L camera GPIO cannot be written");
		return false;
	}
	if (g->switched) {
		return true;
	}
	if (!pgpio_read_all(g, regs)) {
		give_up("a PM6150L camera GPIO cannot be read");
		return false;
	}
	memcpy(g->saved, regs, sizeof(regs));
	/* Output high, VIN0 (preserve existing VIN if non-zero? live.dts uses VIN0=0), no pull, func 0, enabled */
	uint8_t want[5] = {
		(uint8_t)(regs[0] & ~7u),
		(uint8_t)((regs[1] & ~7u) | 5u),
		(uint8_t)((regs[2] & ~3u) | 1u),
		0x80u,
		(uint8_t)(regs[4] | 0x80u),
	};
	g->switched = true;
	for (int i = 0; i < 5; i++) {
		if (want[i] != regs[i] && !pgpio_put(g, pgpio_which[i], want[i], false)) {
			return false;
		}
	}
	if (ramp_us != 0) {
		spin_us(ramp_us);
	}
	say("camera: %s on (high)\n", g->name);
	return true;
}

static void
pgpio_off(unsigned idx)
{
	struct pmic_gpio *g = &pgpios[idx];
	uint8_t now[5] = { 0 };

	if (idx >= PG_COUNT || !g->switched) {
		return;
	}
	/* Drive low first before restoring saved config */
	(void)pgpio_put(g, PGPIO_OUT_SOURCE_CTL, 0x00, true);
	spin_us(10);
	if (pgpio_read_all(g, now)) {
		for (int i = 4; i >= 0; i--) {
			if (now[i] != g->saved[i]) {
				(void)pgpio_put(g, pgpio_which[i], g->saved[i], true);
			}
		}
	}
	g->switched = false;
	say("camera: %s off (restored)\n", g->name);
}

static void
show_pgpios(void)
{
	for (unsigned i = 0; i < PG_COUNT; i++) {
		struct pmic_gpio *g = &pgpios[i];
		uint8_t type = 0, subtype = 0, sts = 0, regs[5] = { 0 };

		if (!g->found) {
			say("camera: %s (0x%03x): no SPMI channel\n", g->name, g->id);
			continue;
		}
		if (pgpio_read(g, PGPIO_TYPE, &type) == NULL && pgpio_read(g, PGPIO_SUBTYPE, &subtype) == NULL &&
		    pgpio_read(g, PGPIO_RT_STS, &sts) == NULL && pgpio_read_all(g, regs)) {
			say("camera: %s (ch %u, %s): type %02x/%02x sts %u regs %02x %02x %02x %02x %02x\n",
			    g->name, g->channel, g->writable ? "rw" : "ro", type, subtype, sts & 1,
			    regs[0], regs[1], regs[2], regs[3], regs[4]);
		} else {
			say("camera: %s (ch %u): read failed\n", g->name, g->channel);
		}
	}
}

/* ---- RPMh (cmd-db + shared DRV2 active TCS via rpmh.h) ---------------------------------------------- */

#define CMD_DB_PHYS             (darwin_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (darwin_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (darwin_board()->rpmh.rsc)
#define RSC_TCS_BASE            (darwin_board()->rpmh.tcs_offset)

#define VRM_VOLTAGE             0x0
#define VRM_ENABLE              0x4
#define VRM_MODE                0x8
#define VRM_MODE_HPM            7u

#define CX_LEVEL                128u    /* SVS */
#define MX_LEVEL                192u    /* SVS_L1 (up to 1600 MHz Fabia PLLs) */

static const struct cmd_db_header *cmd_db;
static vm_offset_t rsc;

static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned max, unsigned *count)
{
	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	return darwin_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, max, count);
}

static int
rail_position(const char *name, uint32_t want, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count = 0;

	*address = rpmh_resource(name, levels, 16, &count);
	for (unsigned l = 0; *address != 0 && l < count; l++) {
		if (levels[l] >= want) {
			return (int)l;
		}
	}
	return -1;
}

static bool
rpmh_vrm_vote(const char *name, uint32_t mv, bool with_mode, bool on, bool *voted_flag)
{
	uint16_t dummy[1];
	unsigned count = 0;
	uint32_t base = rpmh_resource(name, dummy, 1, &count);

	if (base == 0) {
		say("camera: RPMh has no %s\n", name);
		return false;
	}
	if (!on && !*voted_flag) {
		return true;
	}
	uint32_t addrs[3], vals[3];
	unsigned n = 0;

	if (on) {
		addrs[n] = base + VRM_VOLTAGE;
		vals[n++] = mv;
		if (with_mode) {
			addrs[n] = base + VRM_MODE;
			vals[n++] = VRM_MODE_HPM;
		}
		addrs[n] = base + VRM_ENABLE;
		vals[n++] = 1;
	} else {
		addrs[n] = base + VRM_ENABLE;
		vals[n++] = 0;
		if (with_mode) {
			addrs[n] = base + VRM_MODE;
			vals[n++] = 0;
		}
		addrs[n] = base + VRM_VOLTAGE;
		vals[n++] = 0;
	}
	const char *problem = darwin_rpmh_send_shared(rsc, RSC_TCS_BASE, addrs, vals, n, leaving);

	if (on && problem == NULL) {
		*voted_flag = true;
	} else if (!on && problem == NULL) {
		*voted_flag = false;
	}
	if (problem != NULL) {
		say("camera: RPMh %s (%#x) %s failed: %s\n", name, base, on ? "on" : "off", problem);
		return false;
	}
	say("camera: RPMh %s (%#x) %s (%u mV)\n", name, base, on ? "on" : "given back", on ? mv : 0);
	return true;
}

static bool vrm_ldoa13_voted, vrm_ldoa4_voted, vrm_ldoc3_voted;
static bool vrm_bobc1_voted, vrm_smpa5_voted, vrm_smpc8_voted;
static bool rails_voted;

static bool
titan_rails(bool on)
{
	uint32_t addrs[2], vals[2];
	int cx = rail_position("cx.lvl", CX_LEVEL, &addrs[0]);
	int mx = rail_position("mx.lvl", MX_LEVEL, &addrs[1]);

	if (cx < 0 || mx < 0) {
		say("camera: RPMh has no position for CX %u or MX %u\n", CX_LEVEL, MX_LEVEL);
		return false;
	}
	if (!on && !rails_voted) {
		return true;
	}
	vals[0] = on ? (uint32_t)cx : 0;
	vals[1] = on ? (uint32_t)mx : 0;
	const char *problem = darwin_rpmh_send_shared(rsc, RSC_TCS_BASE, addrs, vals, 2, leaving);

	if (on && problem == NULL) {
		rails_voted = true;
	} else if (!on && problem == NULL) {
		rails_voted = false;
	}
	say("camera: RPMh CX (%#x) pos %u, MX (%#x) pos %u: %s\n", addrs[0], vals[0], addrs[1], vals[1],
	    problem == NULL ? (on ? "on" : "given back") : problem);
	if (problem != NULL) {
		return false;
	}
	if (on) {
		/* CSIPHY supplies: ldoa4 (0.912 V) and ldoc3 (1.2 V) */
		if (!rpmh_vrm_vote("ldoa4", 912, true, true, &vrm_ldoa4_voted) ||
		    !rpmh_vrm_vote("ldoc3", 1200, true, true, &vrm_ldoc3_voted)) {
			return false;
		}
	} else {
		(void)rpmh_vrm_vote("ldoc3", 0, true, false, &vrm_ldoc3_voted);
		(void)rpmh_vrm_vote("ldoa4", 0, true, false, &vrm_ldoa4_voted);
	}
	return true;
}

/* ---- refgen@0x88e7000 (CSIPHY reference generator: drivers/regulator/refgen.c) ---------------------- */

#define REFGEN_PHYS             0x088e7000UL
#define REFGEN_BIAS_EN          0x08    /* [2:0] 0x7 enable, 0x6 disable */
#define REFGEN_BG_CTRL          0x14    /* [2:1] 0x6 enable, 0x4 disable */

static vm_offset_t refgen;
static bool refgen_switched;

static void
refgen_up(void)
{
	if (refgen == 0) {
		refgen = ml_io_map(REFGEN_PHYS, 0x1000);
	}
	uint32_t bg = rd(refgen + REFGEN_BG_CTRL), bias = rd(refgen + REFGEN_BIAS_EN);

	if ((bg & 0x6u) == 0x6u && (bias & 0x7u) == 0x7u) {
		say("camera: refgen already enabled (bg %#x, bias %#x)\n", bg, bias);
		return;
	}
	wr(refgen + REFGEN_BG_CTRL, (bg & ~0x6u) | 0x6u);
	wr(refgen + REFGEN_BIAS_EN, 0x7u);
	spin_us(10);
	refgen_switched = true;
	say("camera: refgen enabled (bg %#x, bias %#x)\n", rd(refgen + REFGEN_BG_CTRL), rd(refgen + REFGEN_BIAS_EN));
}

static void
refgen_down(void)
{
	if (!refgen_switched || refgen == 0) {
		return;
	}
	wr(refgen + REFGEN_BIAS_EN, 0x6u);
	wr(refgen + REFGEN_BG_CTRL, (rd(refgen + REFGEN_BG_CTRL) & ~0x6u) | 0x4u);
	refgen_switched = false;
	say("camera: refgen disabled\n");
}

/* ---- SM7125 GCC & CamCC clocks (gcc-atoll.c, camcc-atoll.c) ----------------------------------------- */

#define GCC_PHYS                0x00100000UL
#define GCC_CAMERA_AHB_CBCR     0x0b008u
#define GCC_CAMERA_HF_AXI_CBCR  0x0b020u
#define GCC_CAMERA_XO_CBCR      0x0b02cu

#define CAMCC_PHYS              0x0ad00000UL
#define CAMCC_SIZE              0x10000UL
#define TITAN_TOP_GDSCR         0x0b134u
#define TITAN_TOP_CFG_GDSCR     0x0b138u
#define GDSC_COLLAPSE           1u
#define GDSC_ON                 (1u << 31)
#define CFG_GDSC_PWR_UP_DONE    (1u << 16)
#define CFG_GDSC_PWR_DN_DONE    (1u << 15)

/* Fabia PLLs (camcc-atoll.c, clk-alpha-pll.c) */
#define PLL0_OFF                0x0000u         /* 600 MHz: L=0x1f, frac=0x4000 */
#define PLL3_OFF                0x3000u         /* 1080 MHz: L=0x38, frac=0x4000 */
#define FABIA_MODE              0x00u
#define FABIA_L_VAL             0x04u
#define FABIA_CAL_L_VAL         0x08u
#define FABIA_USER_CTL_LO       0x0cu
#define FABIA_USER_CTL_HI       0x10u
#define FABIA_OPMODE            0x2cu
#define FABIA_FRAC_VAL          0x38u

/* RCGs & branches (camcc-atoll.c) */
#define RCG_SLOW_AHB            0x6058u         /* 80 MHz = PLL0_OUT_EVEN (src 6) / 7.5 */
#define RCG_CPHY_RX             0x9064u         /* 270 MHz = PLL3_OUT_MAIN (src 5) / 4 */
#define RCG_IFE_LITE            0xb004u         /* 360 MHz = PLL3_OUT_MAIN (src 5) / 3 */
#define RCG_IFE_LITE_CSID       0xb024u         /* 270 MHz = PLL3_OUT_MAIN (src 5) / 4 */

#define BR_CPAS_AHB             0xb11cu
#define BR_CAMNOC_AXI           0xb124u
#define BR_SOC_AHB              0xb140u
#define BR_CORE_AHB             0xb144u
#define BR_IFE_LITE             0xb01cu
#define BR_IFE_LITE_CSID        0xb03cu
#define BR_IFE_LITE_CPHY_RX     0xb044u

static vm_offset_t gcc, camcc;
static bool gdsc_switched, mclk_switched;
static bool pll0_on, pll3_on;

#include "qcom_cc.h"

static bool
camcc_wait(uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t w = 0; w <= us; w += 10) {
		if ((rd(camcc + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

static bool
cc_put(const struct darwin_cc *cc, uint32_t offset, uint32_t value, uint32_t check, const char *name)
{
	wr(cc->base + offset, value);
	if (check == 0 || (rd(cc->base + offset) & check) == (value & check)) {
		return true;
	}
	say("camera: %s %s %#x <- %#x, reads %#x\n", cc->name, name, offset, value, rd(cc->base + offset));
	give_up("a clock register did not read back");
	return false;
}

static struct darwin_cc cc_camcc = { .name = "camcc", .put = cc_put };
static struct darwin_cc cc_gcc   = { .name = "gcc",   .put = cc_put };
static struct darwin_cc_journal gdsc_clocks, mclk_journal, titan_clocks;

static bool
gdsc_is_on(void)
{
	uint32_t gdscr = rd(camcc + TITAN_TOP_GDSCR);
	uint32_t cfg = rd(camcc + TITAN_TOP_CFG_GDSCR);

	return !(gdscr & GDSC_COLLAPSE) && ((gdscr & GDSC_ON) || (cfg & CFG_GDSC_PWR_UP_DONE));
}

static bool
gdsc_on(void)
{
	cc_gcc.base = gcc;
	cc_camcc.base = camcc;
	/* gcc_camera_xo_clk (0xb02c) is CLK_IS_CRITICAL in Linux gcc-atoll.c and clocks CamCC's GDSC FSM & MCLK */
	if (!darwin_cc_branch_on(&gdsc_clocks, &cc_gcc, GCC_CAMERA_AHB_CBCR, "gcc_camera_ahb") ||
	    !darwin_cc_branch_on(&gdsc_clocks, &cc_gcc, GCC_CAMERA_XO_CBCR, "gcc_camera_xo")) {
		give_up("GCC camera AHB/XO clock did not enable");
		return false;
	}
	uint32_t found = rd(camcc + TITAN_TOP_GDSCR), cfg = rd(camcc + TITAN_TOP_CFG_GDSCR);

	if (gdsc_is_on()) {
		say("camera: titan_top_gdsc already on (gdscr %#x, cfg %#x)\n", found, cfg);
		return true;
	}
	if (!cc_put(&cc_camcc, TITAN_TOP_GDSCR, found & ~GDSC_COLLAPSE, GDSC_COLLAPSE, "titan_top_gdsc")) {
		return false;
	}
	gdsc_switched = true;
	bool on = false;

	for (unsigned w = 0; w <= 5000; w += 10) {
		if (gdsc_is_on()) {
			on = true;
			break;
		}
		spin_us(10);
	}
	if (!on) {
		say("camera: titan_top_gdsc did not come on (gdscr %#x, cfg %#x, gcc xo %#x)\n",
		    rd(camcc + TITAN_TOP_GDSCR), rd(camcc + TITAN_TOP_CFG_GDSCR), rd(gcc + GCC_CAMERA_XO_CBCR));
		give_up("titan_top_gdsc did not come on");
		return false;
	}
	spin_us(10);
	say("camera: titan_top_gdsc on (gdscr %#x, cfg %#x)\n",
	    rd(camcc + TITAN_TOP_GDSCR), rd(camcc + TITAN_TOP_CFG_GDSCR));
	return true;
}

static void
gdsc_off(void)
{
	if (gdsc_switched) {
		wr(camcc + TITAN_TOP_GDSCR, rd(camcc + TITAN_TOP_GDSCR) | GDSC_COLLAPSE);
		bool off = false;

		for (unsigned w = 0; w <= 2000; w += 10) {
			uint32_t gdscr = rd(camcc + TITAN_TOP_GDSCR);
			uint32_t cfg = rd(camcc + TITAN_TOP_CFG_GDSCR);

			if (!(gdscr & GDSC_ON) && ((cfg & CFG_GDSC_PWR_DN_DONE) || !(cfg & CFG_GDSC_PWR_UP_DONE))) {
				off = true;
				break;
			}
			spin_us(10);
		}
		gdsc_switched = false;
		say("camera: titan_top_gdsc %s (gdscr %#x, cfg %#x)\n", off ? "off" : "NOT OFF",
		    rd(camcc + TITAN_TOP_GDSCR), rd(camcc + TITAN_TOP_CFG_GDSCR));
	}
	(void)darwin_cc_undo(&gdsc_clocks);
}

/* Fabia PLL bring-up / shutdown (clk-alpha-pll.c: clk_fabia_pll_configure + clk_fabia_pll_enable) */
static bool
fabia_pll_up(uint32_t off, uint32_t l_val, uint32_t frac, const char *name, bool *on_flag)
{
	uint32_t mode = rd(camcc + off + FABIA_MODE);

	if ((mode & 1u) && (rd(camcc + off + FABIA_OPMODE) & 1u)) {
		say("camera: camcc %s already running (mode %#x)\n", name, mode);
		return true;
	}
	wr(camcc + off + FABIA_L_VAL, l_val);
	wr(camcc + off + FABIA_CAL_L_VAL, 0x3fu);
	wr(camcc + off + FABIA_FRAC_VAL, frac);
	wr(camcc + off + FABIA_USER_CTL_LO, 0x00000001u);
	wr(camcc + off + FABIA_USER_CTL_HI, 0x00004805u);
	/* bypass HW update logic, outputs off, standby, out of reset, then run */
	wr(camcc + off + FABIA_MODE, (rd(camcc + off + FABIA_MODE) | (1u << 23)) & ~1u);
	wr(camcc + off + FABIA_OPMODE, 0u);
	darwin_barrier();
	wr(camcc + off + FABIA_MODE, rd(camcc + off + FABIA_MODE) | (1u << 2));
	*on_flag = true;
	wr(camcc + off + FABIA_OPMODE, 1u);
	if (!camcc_wait(off + FABIA_MODE, 1u << 31, 1u << 31, 2000)) {
		say("camera: camcc %s did not lock (mode %#x, opmode %#x)\n", name,
		    rd(camcc + off + FABIA_MODE), rd(camcc + off + FABIA_OPMODE));
		give_up("a Fabia PLL did not lock");
		return false;
	}
	wr(camcc + off + FABIA_USER_CTL_LO, rd(camcc + off + FABIA_USER_CTL_LO) | 0x7u);
	wr(camcc + off + FABIA_MODE, rd(camcc + off + FABIA_MODE) | 1u);
	darwin_barrier();
	say("camera: camcc %s locked (mode %#x, user %#x)\n", name,
	    rd(camcc + off + FABIA_MODE), rd(camcc + off + FABIA_USER_CTL_LO));
	return true;
}

static void
fabia_pll_down(uint32_t off, const char *name, bool *on_flag)
{
	if (!*on_flag) {
		return;
	}
	wr(camcc + off + FABIA_MODE, rd(camcc + off + FABIA_MODE) & ~1u);
	wr(camcc + off + FABIA_USER_CTL_LO, rd(camcc + off + FABIA_USER_CTL_LO) & ~0x7u);
	wr(camcc + off + FABIA_OPMODE, 0u);
	wr(camcc + off + FABIA_MODE, rd(camcc + off + FABIA_MODE) & ~(1u << 2));
	*on_flag = false;
	say("camera: camcc %s off (mode %#x)\n", name, rd(camcc + off + FABIA_MODE));
}

/* ---- joyeuse sensors & wiring ----------------------------------------------------------------------- */

enum {
	REGS_SMIA,                      /* 16-bit addr/data: 0x0340 VTS, 0x0202 exp, 0x0204 gain */
	REGS_OV16,                      /* 16-bit addr, 8-bit data: 0x380e/f VTS, 0x3500..2 exp, 0x3508/9 gain */
};

struct miatoll_sensor {
	const char *    name;
	const char *    chip;
	const char *    tab;
	const char *    bus_name;
	unsigned        sda, scl, reset;
	unsigned        mclk_pin, mclk_func;
	uint32_t        mclk_cmd, mclk_cbcr;
	unsigned        csiphy;
	uint32_t        phy_cbcr, timer_cmd, timer_cbcr;
	int             vana_pgpio;     /* PG_* index, -1 if none */
	int             vana_pgpio2;    /* optional secondary gpio-vana (PM6150L GPIO4), -1 if none */
	unsigned        vdig_gpio;      /* TLMM GPIO for cam_vdig (0 if none) */
	unsigned        custom2_gpio;   /* TLMM GPIO for cam_v_custom2 (0 if none) */
	bool            vio_ldoa13;
	bool            needs_bobc1, needs_smpa5, needs_smpc8;
	bool            focus_motor;
	int             af_pgpio;       /* PG_WIDE_AFVDD or -1 */
	uint8_t         regs, bayer, pattern_bayer;
	uint8_t         upside_down;
	uint16_t        gain_unity, gain_max;
	uint32_t        default_mode;   /* preferred mode for cam=5 (~0u = auto) */
};

static const struct miatoll_sensor sensors[] = {
	{
		/* cam-sensor@0: 64MP rear main wide (Samsung S5KGW1, 3 C-PHY trios, DW9800 AF) */
		.name = "wide (S5KGW1)", .chip = "S5KGW1", .tab = "camera-s5kgw1.tab",
		.bus_name = "CCI 0 master 0", .sda = 17, .scl = 18, .reset = 25,
		.mclk_pin = 14, .mclk_func = 1, .mclk_cmd = 0x4024, .mclk_cbcr = 0x403c,
		.csiphy = 1, .phy_cbcr = 0x5044, .timer_cmd = 0x5028, .timer_cbcr = 0x5040,
		.vana_pgpio = PG_WIDE_AVDD1, .vana_pgpio2 = -1,
		.vdig_gpio = 42, .custom2_gpio = 42, .vio_ldoa13 = true,
		.needs_bobc1 = true, .needs_smpa5 = true, .needs_smpc8 = true,
		.focus_motor = true, .af_pgpio = PG_WIDE_AFVDD,
		.regs = REGS_SMIA, .bayer = 1 /* GRBG */, .pattern_bayer = 1,
		.upside_down = 1, .gain_unity = 32, .gain_max = 0x200, .default_mode = 1, /* 4640x3472 30fps */
	},
	{
		/* cam-sensor@2: 16MP front selfie (OmniVision OV16A1Q, 4 D-PHY lanes) */
		.name = "front (OV16A1Q)", .chip = "OV16A1Q", .tab = "camera-ov16a1q.tab",
		.bus_name = "CCI 1 master 0", .sda = 27, .scl = 28, .reset = 32,
		.mclk_pin = 13, .mclk_func = 1, .mclk_cmd = 0x4004, .mclk_cbcr = 0x401c,
		.csiphy = 3, .phy_cbcr = 0x508c, .timer_cmd = 0x5070, .timer_cbcr = 0x5088,
		.vana_pgpio = PG_ULTRA_AVDD, .vana_pgpio2 = PG_VANA_AUX,
		.vdig_gpio = 72, .custom2_gpio = 117, .vio_ldoa13 = true,
		.needs_bobc1 = true, .needs_smpa5 = true, .needs_smpc8 = false,
		.focus_motor = false, .af_pgpio = -1,
		.regs = REGS_OV16, .bayer = 3 /* BGGR */, .pattern_bayer = 0,
		.upside_down = 1, .gain_unity = 0x100, .gain_max = 0xf80, .default_mode = 1, /* 2304x1728 30fps */
	},
	{
		/* cam-sensor@3: 8MP rear ultra-wide (OmniVision OV8856, 2 D-PHY lanes) */
		.name = "ultra (OV8856)", .chip = "OV8856", .tab = "camera-ov8856.tab",
		.bus_name = "CCI 0 master 1", .sda = 19, .scl = 20, .reset = 30,
		.mclk_pin = 23, .mclk_func = 2, .mclk_cmd = 0x4084, .mclk_cbcr = 0x409c,
		.csiphy = 0, .phy_cbcr = 0x5020, .timer_cmd = 0x5004, .timer_cbcr = 0x501c,
		.vana_pgpio = PG_ULTRA_AVDD, .vana_pgpio2 = PG_VANA_AUX,
		.vdig_gpio = 72, .custom2_gpio = 0, .vio_ldoa13 = true,
		.needs_bobc1 = true, .needs_smpa5 = true, .needs_smpc8 = false,
		.focus_motor = false, .af_pgpio = -1,
		.regs = REGS_OV16, .bayer = 3 /* BGGR */, .pattern_bayer = 0,
		.upside_down = 0, .gain_unity = 0x80, .gain_max = 0x7c0, .default_mode = 0,
	},
	{
		/* cam-sensor@4: 5MP rear macro (Samsung S5K5E9, 2 D-PHY lanes) */
		.name = "macro (S5K5E9)", .chip = "S5K5E9", .tab = "camera-s5k5e9.tab",
		.bus_name = "CCI 0 master 1", .sda = 19, .scl = 20, .reset = 24,
		.mclk_pin = 15, .mclk_func = 1, .mclk_cmd = 0x4044, .mclk_cbcr = 0x405c,
		.csiphy = 2, .phy_cbcr = 0x5068, .timer_cmd = 0x504c, .timer_cbcr = 0x5064,
		.vana_pgpio = PG_ULTRA_AVDD, .vana_pgpio2 = -1,
		.vdig_gpio = 72, .custom2_gpio = 0, .vio_ldoa13 = true,
		.needs_bobc1 = true, .needs_smpa5 = true, .needs_smpc8 = false,
		.focus_motor = false, .af_pgpio = -1,
		.regs = REGS_SMIA, .bayer = 1 /* GRBG */, .pattern_bayer = 1,
		.upside_down = 0, .gain_unity = 32, .gain_max = 0x200, .default_mode = 0,
	},
};
#define SENSOR_COUNT            ((unsigned)(sizeof(sensors) / sizeof(sensors[0])))
#define DARWIN_BACK_INDEX       0u
#define DARWIN_FRONT_INDEX      1u

static unsigned hw_index;
static const struct miatoll_sensor *hw = &sensors[0];

/* ---- sensor pins & RWCTAB02 tables ------------------------------------------------------------------ */

struct ctab_head {
	char            magic[8];       /* "RWCTAB02" */
	uint32_t        slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct ctab_mode {
	uint32_t        width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct ctab_entry {
	uint16_t        address, data;
	uint8_t         address_bytes, data_bytes, operation, zero;
	uint32_t        delay_us;
};

static const struct ctab_head *ctab;
static const struct ctab_mode *ctab_modes;
static const uint8_t *ctab_power, *ctab_tables;
static uint64_t ctab_size;

static uint32_t found_reset_cfg, found_reset_io, found_mclk_cfg;
static bool pins_found, reset_driven, powered;
static uint32_t found_tlmm_supply_cfg[2], found_tlmm_supply_io[2];
static unsigned tlmm_supply_pin[2];
static bool tlmm_supply_switched[2];

static void
select_sensor(unsigned i)
{
	hw_index = i < SENSOR_COUNT ? i : 0;
	hw = &sensors[hw_index];
	cci_bus.name = hw->bus_name;
	cci_bus.sda = hw->sda;
	cci_bus.scl = hw->scl;
	ctab = NULL;
	pins_found = false;
}

static void
find_pins(void)
{
	found_reset_cfg = rd(gpio_cfg_reg(hw->reset));
	found_reset_io = rd(gpio_io_reg(hw->reset));
	found_mclk_cfg = rd(gpio_cfg_reg(hw->mclk_pin));
	pins_found = true;
}

static void
reset_pin(bool high)
{
	wr(gpio_io_reg(hw->reset), high ? 2 : 0);
	wr(gpio_cfg_reg(hw->reset), CFG_OUTPUT | CFG_DRIVE_MA(2));
}

static bool
tlmm_supply_on(unsigned slot, unsigned pin, const char *label)
{
	if (pin == 0 || gpio_base(pin) == 0) {
		return true;
	}
	if (tlmm_supply_switched[slot] && tlmm_supply_pin[slot] == pin) {
		return true;
	}
	found_tlmm_supply_cfg[slot] = rd(gpio_cfg_reg(pin));
	found_tlmm_supply_io[slot] = rd(gpio_io_reg(pin));
	tlmm_supply_pin[slot] = pin;
	tlmm_supply_switched[slot] = true;
	wr(gpio_io_reg(pin), 2);
	wr(gpio_cfg_reg(pin), CFG_OUTPUT | CFG_DRIVE_MA(2));
	if ((rd(gpio_cfg_reg(pin)) & 0x3ff) != (CFG_OUTPUT | CFG_DRIVE_MA(2)) || !(rd(gpio_io_reg(pin)) & 2)) {
		say("camera: gpio%u (%s) did not read back high\n", pin, label);
		give_up("a TLMM supply GPIO did not read back");
		return false;
	}
	spin_us(150);
	say("camera: gpio%u (%s) high\n", pin, label);
	return true;
}

static void
tlmm_supply_off(unsigned slot)
{
	if (!tlmm_supply_switched[slot]) {
		return;
	}
	unsigned pin = tlmm_supply_pin[slot];

	wr(gpio_io_reg(pin), 0);
	spin_us(10);
	wr(gpio_io_reg(pin), found_tlmm_supply_io[slot] & 2);
	wr(gpio_cfg_reg(pin), found_tlmm_supply_cfg[slot]);
	tlmm_supply_switched[slot] = false;
	say("camera: gpio%u supply off (restored)\n", pin);
}

static bool
mclk_on(uint32_t khz)
{
	if (khz != 19200) {
		say("camera: MCLK %u kHz not supported (expected 19200 kHz)\n", khz);
		give_up("unsupported MCLK rate");
		return false;
	}
	if (rd(camcc + hw->mclk_cbcr) & 1) {
		say("camera: MCLK branch %#x already on: leaving as is\n", hw->mclk_cbcr);
		return true;
	}
	cc_camcc.base = camcc;
	const struct darwin_cc_rcg rcg = { .source = 0, .halves = 2 };

	mclk_switched = true;
	if (!darwin_cc_rcg_set(&mclk_journal, &cc_camcc, hw->mclk_cmd, &rcg, 8, "mclk_rcg") ||
	    !darwin_cc_branch_on(NULL, &cc_camcc, hw->mclk_cbcr, "mclk_branch")) {
		give_up("MCLK did not start");
		return false;
	}
	wr(gpio_cfg_reg(hw->mclk_pin), CFG_FUNCTION(hw->mclk_func) | CFG_DRIVE_MA(4));
	say("camera: MCLK on at 19.2 MHz (gpio%u func %u, branch %#x)\n",
	    hw->mclk_pin, hw->mclk_func, rd(camcc + hw->mclk_cbcr));
	return true;
}

static void
mclk_off(void)
{
	if (!mclk_switched) {
		return;
	}
	if (pins_found) {
		wr(gpio_cfg_reg(hw->mclk_pin), found_mclk_cfg);
	}
	cc_camcc.base = camcc;
	(void)darwin_cc_branch_off(&cc_camcc, hw->mclk_cbcr, "mclk_branch");
	(void)darwin_cc_undo(&mclk_journal);
	mclk_switched = false;
}

static bool
ctab_load(void)
{
	const uint8_t *at, *end;

	ctab = (const struct ctab_head *)darwin_wifi_file(hw->tab, &ctab_size);
	if (ctab == NULL || ctab_size < sizeof(*ctab) || memcmp(ctab->magic, "RWCTAB02", 8) != 0 ||
	    ctab->modes == 0 || ctab->modes > 16) {
		say("camera: no %s (RWCTAB02) in fw/\n", hw->tab);
		ctab = NULL;
		return false;
	}
	end = (const uint8_t *)ctab + ctab_size;
	ctab_modes = (const struct ctab_mode *)(ctab + 1);
	ctab_power = (const uint8_t *)(ctab_modes + ctab->modes);
	at = ctab_power;
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			ctab = NULL;
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct ctab_entry);
	}
	ctab_tables = at;
	if (ctab_tables + 4 > end) {
		ctab = NULL;
		return false;
	}
	say("camera: %s tables: slave %#x (7b %#x), id %#x@%#x, lanes %#x, %u modes, %u tables\n",
	    hw->name, ctab->slave, ctab->slave >> 1, ctab->id, ctab->id_address,
	    ctab->lane_assign, ctab->modes, *(const uint32_t *)ctab_tables);
	return true;
}

static const struct ctab_entry *
ctab_block(const uint8_t *at, uint32_t blocks, const char *name, uint32_t *count)
{
	const uint8_t *end = (const uint8_t *)ctab + ctab_size;

	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		uint32_t n = *(const uint32_t *)(at + 8);

		if (strncmp((const char *)at, name, 8) == 0 && at + 12 + n * sizeof(struct ctab_entry) <= end) {
			*count = n;
			return (const struct ctab_entry *)(at + 12);
		}
		at += 12 + n * sizeof(struct ctab_entry);
	}
	*count = 0;
	return NULL;
}

static const struct ctab_entry *
ctab_find(const char *name, uint32_t *count)
{
	return ctab == NULL ? NULL : ctab_block(ctab_tables + 4, *(const uint32_t *)ctab_tables, name, count);
}

static uint8_t
sensor_address(void)
{
	return (uint8_t)(ctab->slave >> 1);
}

static void
sensor_delay(uint32_t us)
{
	if (us >= 1000) {
		wait_ms(us / 1000);
		us %= 1000;
	}
	if (us != 0) {
		spin_us(us);
	}
}

static bool
power_step(const struct ctab_entry *e, bool up)
{
	switch (e->address) {
	case 8: /* SENSOR_RESET */
		reset_driven = true;
		reset_pin(e->data != 0);
		break;
	case 0: /* SENSOR_MCLK */
		if (e->data != 0) {
			if (!up || !gdsc_on() || !mclk_on(e->data)) {
				return false;
			}
		} else {
			mclk_off();
		}
		break;
	case 1: /* SENSOR_VANA (in QTI pwrup, config_val 0 still enables using DT voltage) */
		if (up) {
			if (hw->needs_bobc1 && !vrm_bobc1_voted) {
				(void)rpmh_vrm_vote("bobc1", 3008, false, true, &vrm_bobc1_voted);
			}
			if (hw->vana_pgpio >= 0 && !pgpio_on((unsigned)hw->vana_pgpio, 150)) {
				return false;
			}
			if (hw->vana_pgpio2 >= 0 && !pgpio_on((unsigned)hw->vana_pgpio2, 150)) {
				return false;
			}
		} else {
			if (hw->vana_pgpio2 >= 0) {
				pgpio_off((unsigned)hw->vana_pgpio2);
			}
			if (hw->vana_pgpio >= 0) {
				pgpio_off((unsigned)hw->vana_pgpio);
			}
		}
		break;
	case 2: /* SENSOR_VDIG */
		if (up) {
			if (hw->needs_smpa5 && !vrm_smpa5_voted) {
				(void)rpmh_vrm_vote("smpa5", 1744, false, true, &vrm_smpa5_voted);
			}
			if (!tlmm_supply_on(0, hw->vdig_gpio, "vdig")) {
				return false;
			}
		} else {
			tlmm_supply_off(0);
		}
		break;
	case 3: /* SENSOR_VIO */
		if (up) {
			if (hw->vio_ldoa13 && !rpmh_vrm_vote("ldoa13", 1800, true, true, &vrm_ldoa13_voted)) {
				return false;
			}
		} else {
			if (hw->vio_ldoa13) {
				(void)rpmh_vrm_vote("ldoa13", 0, true, false, &vrm_ldoa13_voted);
			}
		}
		break;
	case 6: /* SENSOR_CUSTOM_REG1 (unused on joyeuse GW1/OV16A1Q/OV8856/S5K5E9) */
		break;
	case 7: /* SENSOR_CUSTOM_REG2 (wide_ldo_dvdd2 1.05V on GPIO 42 / front_ldo_dvdd on GPIO 117) */
		if (up) {
			if (hw->needs_smpc8 && !vrm_smpc8_voted) {
				(void)rpmh_vrm_vote("smpc8", 1120, false, true, &vrm_smpc8_voted);
			}
			if (!tlmm_supply_on(1, hw->custom2_gpio, "custom2")) {
				return false;
			}
		} else {
			tlmm_supply_off(1);
		}
		break;
	case 9: /* SENSOR_STANDBY */
		break;
	default:
		say("camera: unknown power step kind %u (val %u)\n", e->address, e->data);
		give_up("unrecognized power step");
		return false;
	}
	sensor_delay(e->delay_us);
	return true;
}

static bool
power_up(void)
{
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrup", &count) : NULL;

	if (e == NULL) {
		give_up("no pwrup sequence");
		return false;
	}
	powered = true;
	for (uint32_t i = 0; i < count; i++) {
		if (!power_step(&e[i], true)) {
			return false;
		}
	}
	say("camera: %s powered up (%u steps)\n", hw->name, count);
	return true;
}

static void
power_down(void)
{
	bool was = powered || mclk_switched || gdsc_switched || reset_driven ||
	    tlmm_supply_switched[0] || tlmm_supply_switched[1] ||
	    vrm_ldoa13_voted || vrm_bobc1_voted || vrm_smpa5_voted || vrm_smpc8_voted;

	for (unsigned i = 0; i < PG_COUNT; i++) {
		was |= pgpios[i].switched;
	}
	if (!was) {
		return;
	}
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrdn", &count) : NULL;

	for (uint32_t i = 0; e != NULL && i < count; i++) {
		(void)power_step(&e[i], false);
	}
	mclk_off();
	if (reset_driven) {
		reset_pin(false);
	}
	tlmm_supply_off(1);
	tlmm_supply_off(0);
	for (unsigned i = 0; i < PG_COUNT; i++) {
		pgpio_off(i);
	}
	(void)rpmh_vrm_vote("ldoa13", 0, true, false, &vrm_ldoa13_voted);
	(void)rpmh_vrm_vote("smpc8", 0, false, false, &vrm_smpc8_voted);
	(void)rpmh_vrm_vote("smpa5", 0, false, false, &vrm_smpa5_voted);
	(void)rpmh_vrm_vote("bobc1", 0, false, false, &vrm_bobc1_voted);
	gdsc_off();
	if (reset_driven && pins_found) {
		wr(gpio_io_reg(hw->reset), found_reset_io & 2);
		wr(gpio_cfg_reg(hw->reset), found_reset_cfg);
		reset_driven = false;
	}
	powered = false;
	say("camera: %s powered down\n", hw->name);
}

static bool
read_chip_id(void)
{
	uint8_t where[2] = { (uint8_t)(ctab->id_address >> 8), (uint8_t)ctab->id_address };
	uint8_t id[4] = { 0, 0, 0, 0 };
	unsigned out = ctab->address_bytes == 2 ? 2 : 1;
	unsigned in = ctab->id > 0xff ? 2 : (ctab->data_bytes >= 1 && ctab->data_bytes <= 4 ? ctab->data_bytes : 2);
	uint32_t chip = 0;
	unsigned go;

	for (go = 0; go < 25; go++) {
		if (i2c_transfer(&cci_bus, sensor_address(), out == 2 ? where : where + 1, out, id, in)) {
			break;
		}
		wait_ms(2);
	}
	if (go == 25) {
		say("camera: %s did not answer at 0x%02x on %s\n", hw->name, sensor_address(), hw->bus_name);
		return false;
	}
	for (unsigned i = 0; i < in; i++) {
		chip = chip << 8 | id[i];
	}
	bool match = (chip & ctab->id_mask) == (ctab->id & ctab->id_mask);

	say("camera: %s chip ID: 0x%04x (want 0x%04x, %s%s)\n", hw->name, chip, ctab->id,
	    match ? "OK" : "MISMATCH", go ? ", retried" : "");
	if (match) {
		wait_ms(2);
	}
	return match;
}

static bool
sensor_table(const char *name)
{
	uint32_t count = 0, retries = 0;
	const struct ctab_entry *e = ctab_find(name, &count);

	if (e == NULL) {
		say("camera: %s has no table \"%s\"\n", hw->name, name);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t out[4];
		unsigned n = 0;

		if (e[i].operation != 0 || e[i].address_bytes < 1 || e[i].address_bytes > 2 ||
		    e[i].data_bytes < 1 || e[i].data_bytes > 2) {
			say("camera: \"%s\"[%u]: unsupported op %u (%u/%u B)\n",
			    name, i, e[i].operation, e[i].address_bytes, e[i].data_bytes);
			give_up("unsupported sensor table entry");
			return false;
		}
		if (e[i].address_bytes == 2) {
			out[n++] = (uint8_t)(e[i].address >> 8);
		}
		out[n++] = (uint8_t)e[i].address;
		if (e[i].data_bytes == 2) {
			out[n++] = (uint8_t)(e[i].data >> 8);
		}
		out[n++] = (uint8_t)e[i].data;
		bool ok = false;
		for (unsigned go = 0; !broken && go < 4; go++) {
			if (i2c_transfer(&cci_bus, sensor_address(), out, n, NULL, 0)) {
				retries += go;
				ok = true;
				break;
			}
			wait_ms(1);
		}
		if (!ok) {
			say("camera: \"%s\"[%u]: %#x <- %#x NACK (after retries)\n", name, i, e[i].address, e[i].data);
			return false;
		}
		if (e[i].delay_us != 0) {
			sensor_delay(e[i].delay_us > 100000 ? 100000 : e[i].delay_us);
		}
	}
	if (retries != 0) {
		say("camera: %s \"%s\": %u writes (%u I2C retries)\n", hw->name, name, count, retries);
	} else if (strcmp(name, "holdon") != 0 && strcmp(name, "holdoff") != 0) {
		say("camera: %s \"%s\": %u writes\n", hw->name, name, count);
	}
	return true;
}

static bool
sensor_write(uint16_t address, uint16_t value, bool sixteen)
{
	uint8_t out[4] = { (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(value >> 8), (uint8_t)value };
	const uint8_t *buf = sixteen ? out : (const uint8_t[]){ out[0], out[1], out[3] };
	unsigned len = sixteen ? 4 : 3;

	for (unsigned go = 0; go < 2; go++) {
		if (i2c_transfer(&cci_bus, sensor_address(), buf, len, NULL, 0)) {
			return true;
		}
		spin_us(200);
	}
	return false;
}

/* ---- DW9800 autofocus actuator (wide S5KGW1 @ 0x0c on CCI 0 master 0) ------------------------------- */

#define AF_ADDRESS              0x0c
#define AF_CONTROL              0x02
#define AF_POSITION             0x03
#define AF_MODE                 0x06
#define AF_TIMING               0x07

static uint32_t af_position = DARWIN_CAMERA_NO_FOCUS;

static bool
af_write(uint8_t reg, uint16_t value)
{
	uint8_t out[3] = { reg, (uint8_t)value, 0 };

	if (reg != AF_CONTROL && reg != AF_POSITION && reg != AF_MODE && reg != AF_TIMING) {
		return false;
	}
	if (reg == AF_POSITION) {
		out[1] = (uint8_t)((value >> 8) & 3);
		out[2] = (uint8_t)value;
	}
	return i2c_transfer(&cci_bus, AF_ADDRESS, out, reg == AF_POSITION ? 3 : 2, NULL, 0);
}

static void
af_up(bool sensor_frames)
{
	af_position = DARWIN_CAMERA_NO_FOCUS;
	if (!hw->focus_motor || !sensor_frames) {
		return;
	}
	if (hw->af_pgpio >= 0) {
		if (hw->needs_bobc1 && !vrm_bobc1_voted) {
			(void)rpmh_vrm_vote("bobc1", 3008, false, true, &vrm_bobc1_voted);
		}
		if (!pgpio_on((unsigned)hw->af_pgpio, 2000)) {
			return;
		}
	}
	/*
	 * joyeuse S5KGW1 DW9800 actuator init (from ofilm_s5kgw1.bin):
	 *   0x02 <- 0x01 (power down), 0x02 <- 0x00 (normal), delay 1 ms,
	 *   0x02 <- 0x02 (ringing mode on), 0x06 <- 0x80 (SAC4), 0x07 <- 0x6a (prescaler/period),
	 *   initialCode = 0xb4 (180).
	 */
	if (!af_write(AF_CONTROL, 0x01) || !af_write(AF_CONTROL, 0x00)) {
		say("camera: DW9800 AF motor did not answer at 0x0c\n");
		if (hw->af_pgpio >= 0) {
			pgpio_off((unsigned)hw->af_pgpio);
		}
		return;
	}
	wait_ms(1);
	if (!af_write(AF_CONTROL, 0x02) || !af_write(AF_MODE, 0x80) || !af_write(AF_TIMING, 0x6a) ||
	    !af_write(AF_POSITION, 0xb4)) {
		return;
	}
	wait_ms(10);
	af_position = 0xb4;
	say("camera: DW9800 AF motor ready at %u\n", af_position);
}

static void
af_move(uint32_t position)
{
	if (af_position == DARWIN_CAMERA_NO_FOCUS) {
		return;
	}
	position = position > 1023 ? 1023 : position;
	if (position != af_position && af_write(AF_POSITION, (uint16_t)position)) {
		af_position = position;
	}
}

static void
af_down(void)
{
	if (af_position != DARWIN_CAMERA_NO_FOCUS) {
		while (af_position > 0) {
			uint32_t was = af_position;

			af_move(af_position > 48 ? af_position - 48 : 0);
			if (af_position == was) {
				break;
			}
			wait_ms(10);
		}
		(void)af_write(AF_CONTROL, 0x01);
		af_position = DARWIN_CAMERA_NO_FOCUS;
	}
	if (hw->af_pgpio >= 0) {
		pgpio_off((unsigned)hw->af_pgpio);
	}
}

/* ---- SMMU (0x15000000): IFE streams 0x820, 0x840, 0x860 (avoiding display's 0x800/0x801) ------------ */

#define SMMU_PHYS               0x15000000UL
#define FRAME_ADDRESSES         0x40000000ull
#define CAM_HEADER_BYTES        4096
#define CAM_FRAMES              2
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define CAM_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

struct cam_header {
	char            magic[8];       /* "RWCAM001" */
	uint32_t        width, height;
	uint32_t        stride;
	uint32_t        format;
	uint32_t        bayer;
	uint32_t        frames;
	uint32_t        frame_bytes;
	uint32_t        source;
	char            sensor[16];
	uint32_t        last;
};

extern uint64_t loader_recording[3];
extern lck_mtx_t darwin_smmu_lock;

static vm_offset_t smmu, smmu_second, smmu_context;
static vm_offset_t frames, keep, page_tables;
static uint64_t keep_bytes, frames_bytes;
static uint32_t smmu_match[2] = { ~0u, ~0u };
static uint32_t smmu_old_smr[2], smmu_old_s2cr[2];
static uint32_t smmu_context_n, smmu_pages_size, smmu_pages;
static bool smmu_on, smmu_match_taken[2];

/* Two SMRs cover {0x820, 0x860} and {0x840} without overlapping MDSS {0x800, 0x801} */
static const struct { uint32_t sid, mask; } ife_smrs[2] = {
	{ 0x820u, 0x040u },
	{ 0x840u, 0x000u },
};

static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t idr0 = rd(smmu + SMMU_IDR0), idr1 = rd(smmu + SMMU_IDR1);

	smmu_pages_size = (idr1 >> 31) ? 0x10000u : 0x1000u;
	smmu_pages = 2u << ((idr1 >> 28) & 7);
	if (2 * smmu_pages * smmu_pages_size != 0x100000u) {
		say("camera: unexpected SMMU layout (%u x %#x)\n", smmu_pages, smmu_pages_size);
		return false;
	}
	smmu_match[0] = smmu_match[1] = ~0u;
	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			for (int k = 0; k < 2; k++) {
				if ((((smr & 0x7fff) ^ ife_smrs[k].sid) & ~(((smr >> 16) & 0x7fff) | ife_smrs[k].mask)) == 0) {
					say("camera: SMMU SMR %u (%#x) overlaps IFE SID %#x/%#x\n",
					    n, smr, ife_smrs[k].sid, ife_smrs[k].mask);
					return false;
				}
			}
		} else if (smmu_match[0] == ~0u) {
			smmu_match[0] = n;
			smmu_old_smr[0] = smr;
			smmu_old_s2cr[0] = s2cr;
		} else if (smmu_match[1] == ~0u) {
			smmu_match[1] = n;
			smmu_old_smr[1] = smr;
			smmu_old_s2cr[1] = s2cr;
		}
	}
	for (smmu_context_n = 0; smmu_context_n < (idr1 & 0xff) && used[smmu_context_n]; smmu_context_n++) {
	}
	if (smmu_match[0] == ~0u || smmu_match[1] == ~0u || smmu_context_n >= (idr1 & 0xff)) {
		say("camera: SMMU has no free SMR pair or context\n");
		return false;
	}
	static uint32_t mapped_context = ~0u;
	static vm_offset_t second_page, context_page;

	if (second_page == 0) {
		second_page = ml_io_map(SMMU_PHYS + smmu_pages_size, 0x1000);
	}
	if (mapped_context != smmu_context_n || context_page == 0) {
		context_page = ml_io_map(SMMU_PHYS + (uint64_t)(smmu_pages + smmu_context_n) * smmu_pages_size, 0x1000);
		mapped_context = smmu_context_n;
	}
	smmu_second = second_page;
	smmu_context = context_page;
	if (rd(smmu_context + SMMU_CB_SCTLR) & 1) {
		say("camera: SMMU context %u already active\n", smmu_context_n);
		return false;
	}
	return true;
}

static bool
smmu_put(vm_offset_t base, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("camera: SMMU %#x <- %#x, reads %#x\n", offset, value, rd(base + offset));
		give_up("SMMU register did not read back");
		return false;
	}
	return true;
}

static bool
smmu_up(void)
{
	uint64_t *root, *second, table_root;
	uint32_t thirds = (uint32_t)((frames_bytes + 0x1fffff) >> 21), pages = (uint32_t)(frames_bytes >> 12);

	lck_mtx_lock(&darwin_smmu_lock);
	if (!smmu_find()) {
		lck_mtx_unlock(&darwin_smmu_lock);
		give_up("no free SMMU context/SMR");
		return false;
	}
	if (kmem_alloc(kernel_map, &page_tables, (2 + thirds) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&darwin_smmu_lock);
		give_up("no memory for SMMU page tables");
		return false;
	}
	root = (uint64_t *)page_tables;
	second = (uint64_t *)(page_tables + 4096);
	root[(FRAME_ADDRESSES >> 30) & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *third = (uint64_t *)(page_tables + (2 + t) * 4096);

		second[((FRAME_ADDRESSES >> 21) & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (uint32_t p = 0; p < 512 && t * 512 + p < pages; p++) {
			third[p] = kvtophys(frames + 4096ull * (t * 512 + p)) | CAM_PTE;
		}
	}
	darwin_cache_flush(page_tables, page_tables + (2 + thirds) * 4096);
	table_root = kvtophys(page_tables) | (uint64_t)smmu_context_n << 48;
	say("camera: SMMU ctx %u (%llu KB @ %#llx); SMRs %u (0x820/0x40), %u (0x840/0)\n",
	    smmu_context_n, frames_bytes >> 10, FRAME_ADDRESSES, smmu_match[0], smmu_match[1]);
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, 0, ~0u) ||
	    !smmu_put(smmu_second, SMMU_CBA2R(smmu_context_n), 1, 1) ||
	    !smmu_put(smmu_second, SMMU_CBAR(smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) ||
	    !smmu_put(smmu_context, SMMU_CB_TCR2, SMMU_TCR2, 0) ||
	    !smmu_put(smmu_context, SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR1, 0, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR1 + 4, 0, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_MAIR1, 0, ~0u)) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	wr(smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
	wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	for (unsigned w = 0; rd(smmu_context + SMMU_CB_TLBSTATUS) & 1; w++) {
		if (w > 1000) {
			lck_mtx_unlock(&darwin_smmu_lock);
			give_up("SMMU TLB sync timeout");
			return false;
		}
		spin_us(10);
	}
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1)) {
		lck_mtx_unlock(&darwin_smmu_lock);
		return false;
	}
	smmu_on = true;
	for (int k = 0; k < 2; k++) {
		smmu_match_taken[k] = true;
		if (!smmu_put(smmu, SMMU_S2CR(smmu_match[k]), smmu_context_n, 0x300ff) ||
		    !smmu_put(smmu, SMMU_SMR(smmu_match[k]),
		    (1u << 31) | (ife_smrs[k].mask << 16) | ife_smrs[k].sid, ~0u)) {
			lck_mtx_unlock(&darwin_smmu_lock);
			return false;
		}
	}
	lck_mtx_unlock(&darwin_smmu_lock);
	return true;
}

static void
smmu_faults(void)
{
	if (!smmu_on) {
		return;
	}
	uint32_t status = rd(smmu_context + SMMU_CB_FSR), global = rd(smmu + SMMU_SGFSR);

	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("camera: SMMU clean (ctx %u)\n", smmu_context_n);
		return;
	}
	say("camera: SMMU FAULT ctx %u fsr %#x far %#llx fsynr0 %#x; gfsr %#x gfsynr1 %#x\n",
	    smmu_context_n, status,
	    (uint64_t)rd(smmu_context + SMMU_CB_FAR + 4) << 32 | rd(smmu_context + SMMU_CB_FAR),
	    rd(smmu_context + SMMU_CB_FSYNR0), global, rd(smmu + SMMU_SGFSYNR1));
}

static void
smmu_down(void)
{
	if (!smmu_on && !smmu_match_taken[0] && !smmu_match_taken[1]) {
		return;
	}
	smmu_faults();
	if (!leaving) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	for (int k = 1; k >= 0; k--) {
		if (smmu_match_taken[k]) {
			wr(smmu + SMMU_SMR(smmu_match[k]), smmu_old_smr[k]);
			wr(smmu + SMMU_S2CR(smmu_match[k]), smmu_old_s2cr[k]);
			smmu_match_taken[k] = false;
			smmu_match[k] = ~0u;
		}
	}
	if (smmu_on) {
		wr(smmu_context + SMMU_CB_SCTLR, 0);
		wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
		wr(smmu_context + SMMU_CB_TLBSYNC, 1);
		smmu_on = false;
	}
	if (!leaving) {
		lck_mtx_unlock(&darwin_smmu_lock);
	}
}

/* ---- CSID-lite170 (0xacc8000), VFE-lite170 (0xacc4000), CSIPHY v1.2.2 (0xac65000 + 0x1000*n) -------- */

#define CSID_PHYS               0x0acc8000UL
#define IFE_PHYS                0x0acc4000UL
#define CSIPHY_PHYS(n)          (0x0ac65000UL + 0x1000UL * (n))

#define CSID_HW_VERSION         0x000
#define CSID_RST_STROBES        0x010
#define CSID_CSI2_RX_IRQ_STATUS 0x020
#define CSID_CSI2_RX_IRQ_MASK   0x024
#define CSID_CSI2_RX_IRQ_CLEAR  0x028
#define CSID_RDI0_IRQ_STATUS    0x030
#define CSID_RDI0_IRQ_MASK      0x034
#define CSID_RDI0_IRQ_CLEAR     0x038
#define CSID_TOP_IRQ_STATUS     0x070
#define CSID_TOP_IRQ_MASK       0x074
#define CSID_TOP_IRQ_CLEAR      0x078
#define CSID_IRQ_CMD            0x080
#define CSID_CSI2_RX_CFG0       0x100
#define CSID_CSI2_RX_CFG1       0x104
#define CSID_CSI2_RX_PKTS       0x160
#define CSID_CSI2_RX_ECC        0x164
#define CSID_CSI2_RX_CRC        0x168
#define CSID_RDI0_CFG0          0x200
#define CSID_RDI0_CFG1          0x204
#define CSID_RDI0_CTRL          0x208
#define CSID_RDI0_FRM_DROP_PATTERN 0x20c
#define CSID_RDI0_FRM_DROP_PERIOD  0x210
#define CSID_RDI0_IRQ_SUB_PATTERN  0x214
#define CSID_RDI0_IRQ_SUB_PERIOD   0x218
#define CSID_RDI0_PIX_DROP_PATTERN 0x224
#define CSID_RDI0_PIX_DROP_PERIOD  0x228
#define CSID_RDI0_LINE_DROP_PATTERN 0x22c
#define CSID_RDI0_LINE_DROP_PERIOD  0x230
#define CSID_RDI0_STATUS        0x250
#define CSID_RDI0_BYTES_PING    0x2e0
#define CSID_RDI0_BYTES_PONG    0x2e4
#define CSID_TPG_CTRL           0x600
#define CSID_TPG_VC_CFG0        0x604
#define CSID_TPG_VC_CFG1        0x608
#define CSID_TPG_LFSR_SEED      0x60c
#define CSID_TPG_DT0_CFG0       0x610
#define CSID_TPG_DT0_CFG1       0x614
#define CSID_TPG_DT0_CFG2       0x618
#define CSID_TPG_COLOR_BARS_CFG 0x640
#define CSID_TPG_COMMON_GEN_CFG 0x648
#define TPG_VC                  0xa
#define RAW10_DT                0x2b
#define RAW10_STRIDE(width)     (((width) * 10 / 8 + 15) & ~15u)

#define IFE_HW_VERSION          0x0000
#define IFE_GLOBAL_RESET        0x0018
#define IFE_IRQ_GLOBAL_CLEAR    0x0058
#define IFE_IRQ_MASK0           0x005c
#define IFE_IRQ_MASK1           0x0060
#define IFE_IRQ_CLEAR0          0x0064
#define IFE_IRQ_CLEAR1          0x0068
#define IFE_IRQ_STATUS0         0x006c
#define IFE_IRQ_STATUS1         0x0070
#define IFE_VIOLATION_STATUS    0x007c
#define IFE_REG_UPDATE          0x04ac
#define BUS_HW_VERSION          0x2000
#define BUS_CGC_OVD             0x200c
#define BUS_IRQ_MASK1           0x2048
#define BUS_IRQ_CLEAR0          0x2050
#define BUS_IRQ_CLEAR1          0x2054
#define BUS_IRQ_CLEAR2          0x2058
#define BUS_IRQ_STATUS0         0x205c
#define BUS_IRQ_STATUS1         0x2060
#define BUS_IRQ_STATUS2         0x2064
#define BUS_IRQ_GLOBAL_CLEAR    0x2068
#define BUS_COMP_ERROR          0x206c
#define BUS_ADDR_SYNC_FRAME_HDR 0x2080
#define BUS_ADDR_SYNC_NO_SYNC   0x2084
#define BUS_TEST_CTRL           0x211c
#define WM0_STATUS0             0x2200
#define WM0_STATUS1             0x2204
#define WM0_CFG                 0x2208
#define WM0_IMAGE_ADDR          0x2214
#define WM0_IMAGE_ADDR_OFFSET   0x2218
#define WM0_WIDTH               0x221c
#define WM0_HEIGHT              0x2220
#define WM0_PACKER              0x2224
#define WM0_STRIDE              0x2228
#define WM0_IRQ_SUB_PERIOD      0x2248
#define WM0_IRQ_SUB_PATTERN     0x224c
#define WM0_FRAMEDROP_PERIOD    0x2250
#define WM0_FRAMEDROP_PATTERN   0x2254
#define WM0_FRAME_INC           0x2258
#define WM0_BURST_LIMIT         0x225c

static vm_offset_t csid, ife, csiphy;
static bool csid_running, ife_running, tpg_running, csiphy_running;

static bool
blk_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check)
{
	wr(base + offset, value);
	darwin_barrier();
	if (check && rd(base + offset) != value) {
		say("camera: %s %#x <- %#x, reads %#x\n", what, offset, value, rd(base + offset));
		give_up("camera block register did not read back");
		return false;
	}
	return true;
}

static bool
wait_reg(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t w = 0; w <= us; w += 10) {
		if ((rd(base + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

static bool
clocks_up(void)
{
	cc_camcc.base = camcc;
	cc_gcc.base = gcc;
	static const struct { uint32_t cmd; uint8_t src, halves; const char *name; } rcgs[] = {
		{ RCG_SLOW_AHB,      6, 15, "slow_ahb" },       /* 600 / 7.5 = 80 MHz */
		{ RCG_CPHY_RX,       5,  8, "cphy_rx" },        /* 1080 / 4  = 270 MHz */
		{ RCG_IFE_LITE_CSID, 5,  8, "ife_lite_csid" },  /* 1080 / 4  = 270 MHz */
		{ RCG_IFE_LITE,      5,  6, "ife_lite" },       /* 1080 / 3  = 360 MHz */
	};

	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		const struct darwin_cc_rcg c = { .source = rcgs[i].src, .halves = rcgs[i].halves };

		if (!darwin_cc_rcg_set(&titan_clocks, &cc_camcc, rcgs[i].cmd, &c, 8, rcgs[i].name)) {
			give_up("CamCC RCG did not update");
			return false;
		}
	}
	{
		/* sensor's CSIPHY timer: 300 MHz = PLL0 (src 6) / 2 */
		const struct darwin_cc_rcg c = { .source = 6, .halves = 4 };

		if (!darwin_cc_rcg_set(&titan_clocks, &cc_camcc, hw->timer_cmd, &c, 8, "csiphytimer")) {
			give_up("CSIPHY timer RCG did not update");
			return false;
		}
	}
	const struct { bool is_gcc; uint32_t cbcr; const char *name; } brs[] = {
		{ true,  GCC_CAMERA_AHB_CBCR,    "gcc_camera_ahb" },
		{ true,  GCC_CAMERA_XO_CBCR,     "gcc_camera_xo" },
		{ true,  GCC_CAMERA_HF_AXI_CBCR, "gcc_camera_hf_axi" },
		{ false, BR_SOC_AHB,             "cam_cc_soc_ahb" },
		{ false, BR_CPAS_AHB,            "cam_cc_cpas_ahb" },
		{ false, BR_CAMNOC_AXI,          "cam_cc_camnoc_axi" },
		{ false, hw->phy_cbcr,           "cam_cc_csiphy" },
		{ false, hw->timer_cbcr,         "cam_cc_csiphytimer" },
		{ false, BR_IFE_LITE_CSID,       "cam_cc_ife_lite_csid" },
		{ false, BR_IFE_LITE_CPHY_RX,    "cam_cc_ife_lite_cphy_rx" },
		{ false, BR_IFE_LITE,            "cam_cc_ife_lite" },
	};

	for (unsigned i = 0; i < sizeof(brs) / sizeof(brs[0]); i++) {
		if (!darwin_cc_branch_on(&titan_clocks, brs[i].is_gcc ? &cc_gcc : &cc_camcc, brs[i].cbcr, brs[i].name)) {
			give_up("camera clock branch did not enable");
			return false;
		}
	}
	say("camera: SM7125 CamCC clocks on (5 RCGs, %u branches)\n", (unsigned)(sizeof(brs) / sizeof(brs[0])));
	return true;
}

static void
clocks_down(void)
{
	(void)darwin_cc_undo(&titan_clocks);
}

static bool
csid_reset(void)
{
	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_MASK, 0, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_IRQ_MASK + 0x10 * r, 0, false);
	}
	blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_CLEAR, 0xfffffff, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_IRQ_CLEAR + 0x10 * r, 0x7fff, false);
	}
	blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, 0x80, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_CFG0 + 0x100 * r, 2, false);
	}
	for (unsigned h = 0; h < 2; h++) {
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		if (h) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		blk_put(csid, "CSID", CSID_RST_STROBES, h ? 0x1e : 0x1, false);
		if (!h) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		if (!wait_reg(csid, CSID_TOP_IRQ_STATUS, 1, 1, 100000)) {
			say("camera: CSID %s reset timeout (top irq %#x)\n", h ? "hw" : "reg", rd(csid + CSID_TOP_IRQ_STATUS));
			give_up("CSID reset timeout");
			return false;
		}
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	}
	say("camera: CSID-lite170 reset (ver %#x)\n", rd(csid + CSID_HW_VERSION));
	return true;
}

static bool
csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy)
{
	uint32_t cfg0 = (vc << 22) | (RAW10_DT << 16) | (0xfu << 12) | (1u << 2) | 3u;

	if (!blk_put(csid, "CSID", CSID_CSI2_RX_CFG0,
	    (lanes - 1) | (lane_cfg << 4) | ((uint32_t)cphy << 24) | ((uint32_t)(phy < 0 ? 0 : phy & 3) << 20), true) ||
	    !blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, (1u << 6) | 1u, true)) {
		return false;
	}
	if (phy < 0) {
		if (!blk_put(csid, "CSID", CSID_TPG_VC_CFG0, (1u << 10) | vc, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_VC_CFG1, (0x3ffu << 12) | 0x740, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_LFSR_SEED, 0x12345678, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG0, (width << 16) | height, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG1, RAW10_DT, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG2, ((3u - 1) << 16) | 0x8, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COLOR_BARS_CFG, 1u << 5, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COMMON_GEN_CFG, 0, true)) {
			return false;
		}
	}
	if (!blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_CFG1, 2, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_CTRL, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0 | (1u << 31), true)) {
		return false;
	}
	csid_running = true;
	return blk_put(csid, "CSID", CSID_RDI0_CTRL, 1, true) &&
	       blk_put(csid, "CSID", CSID_RDI0_IRQ_MASK, 0x7eu, true);
}

static bool
tpg_start(void)
{
	if (!blk_put(csid, "CSID", CSID_TPG_CTRL, (4u << 20) | (0x80u << 8) | (3u << 4) | 7u, true)) {
		return false;
	}
	tpg_running = true;
	return true;
}

static bool
ife_config(uint64_t address, uint32_t frame_inc)
{
	blk_put(ife, "IFE", IFE_IRQ_MASK0, 1u << 31, false);
	blk_put(ife, "IFE", IFE_GLOBAL_RESET, 0x3f9f, false);
	if (!wait_reg(ife, IFE_IRQ_STATUS0, 1u << 31, 1u << 31, 100000)) {
		say("camera: IFE-lite170 reset timeout (irq %#x)\n", rd(ife + IFE_IRQ_STATUS0));
		give_up("IFE reset timeout");
		return false;
	}
	blk_put(ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_CLEAR1, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	say("camera: IFE-lite170 reset (ver %#x, bus %#x)\n", rd(ife + IFE_HW_VERSION), rd(ife + BUS_HW_VERSION));
	if (!blk_put(ife, "IFE", BUS_ADDR_SYNC_FRAME_HDR, 0, true) ||
	    !blk_put(ife, "IFE", BUS_CGC_OVD, 0xfffff, false) ||
	    !blk_put(ife, "IFE", BUS_TEST_CTRL, 0, false) ||
	    !blk_put(ife, "IFE", BUS_ADDR_SYNC_NO_SYNC, 0xffffff, false) ||
	    !blk_put(ife, "IFE", WM0_BURST_LIMIT, 0xf, true) ||
	    !blk_put(ife, "IFE", WM0_WIDTH, 0xff01, true) ||
	    !blk_put(ife, "IFE", WM0_HEIGHT, 0, true) ||
	    !blk_put(ife, "IFE", WM0_PACKER, 0, true) ||
	    !blk_put(ife, "IFE", WM0_STRIDE, 0xff01, true) ||
	    !blk_put(ife, "IFE", WM0_FRAMEDROP_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_FRAMEDROP_PATTERN, 1, true) ||
	    !blk_put(ife, "IFE", WM0_IRQ_SUB_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_IRQ_SUB_PATTERN, 1, true) ||
	    !blk_put(ife, "IFE", BUS_IRQ_MASK1, 1, false) ||
	    !blk_put(ife, "IFE", WM0_IMAGE_ADDR, (uint32_t)address, false) ||
	    !blk_put(ife, "IFE", WM0_FRAME_INC, frame_inc, true) ||
	    !blk_put(ife, "IFE", WM0_CFG, 3, true)) {
		return false;
	}
	ife_running = true;
	return blk_put(ife, "IFE", IFE_REG_UPDATE, 0x2, false);
}

/* CSIPHY v1.2.2 (cam_csiphy_1_2_2_hwreg.h from LineageOS android_kernel_xiaomi_sm6250) */
static bool
csiphy_v122_dphy(unsigned settle)
{
	/* Lane positions: 0=DL0(0x000), 1=CLK(0x700), 2=DL1(0x200), 3=DL2(0x400), 4=DL3(0x600) */
	static const uint32_t bases[5] = { 0x000, 0x700, 0x200, 0x400, 0x600 };

	for (unsigned l = 0; l < 5; l++) {
		uint32_t b = bases[l];
		bool clk = (l == 1);

		if (!blk_put(csiphy, "CSIPHY", b + 0x30, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x01, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x34, 0x0f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x10, 0x50, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x0a, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x14, 0x60, true) ||
		    (clk && !blk_put(csiphy, "CSIPHY", b + 0x28, 0x04, true)) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x3c, 0xb8, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x00, clk ? 0x00 : 0xd4, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x04, 0x0c, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x20, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x24, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x08, settle & 0xff, true) ||
		    (clk && !blk_put(csiphy, "CSIPHY", b + 0x0c, 0xa5, true)) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x10, 0x52, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x38, clk ? 0x1f : 0xfe, true)) {
			return false;
		}
		if (!clk) {
			if (!blk_put(csiphy, "CSIPHY", b + 0x5c, 0xc0, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x60, 0x0d, false) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x60, 0x7f, false)) {
				return false;
			}
		}
	}
	return true;
}

static bool
csiphy_v122_cphy(unsigned settle, uint64_t bits_per_trio)
{
	/* csiphy_3ph_v1_2_2_reg + data_rate_delta_table_1_2_2 */
	static const uint32_t trios[3][2] = { { 0x100, 0x980 }, { 0x300, 0xa80 }, { 0x500, 0xb80 } };
	static const uint8_t m_b0_val[3] = { 0x01, 0x03, 0x05 };

	for (unsigned t = 0; t < 3; t++) {
		uint32_t b = trios[t][0], m = trios[t][1];

		if (!blk_put(csiphy, "CSIPHY", b + 0x5c, 0x46, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x10, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x14, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x18, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x10, 0x08, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x14, 0x08, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x18, 0x1a, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x0c, 0xaf, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x68, 0xa0, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x6c, 0x25, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x04, 0x06, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x0c, settle & 0xff, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x08, (settle >> 8) & 0xff, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x14, 0x20, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x50, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x88, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x8c, 0x7f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x90, 0x7f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x18, 0x3e, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x41, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x20, 0x41, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x24, 0x7f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x28, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x44, 0x22, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x60, 0x02, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0xcc, 0x41, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x64, 0x33, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0xdc, 0x50, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x30, m_b0_val[t], true) ||
		    !blk_put(csiphy, "CSIPHY", 0x800, 0x0e, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x04, 0x20, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x34, 0x01, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x2c, 0x35, true)) {
			return false;
		}
	}
	/* data_rate_delta_table_1_2_2: 0 <= 5.7G, 1 <= 7.98G, 2 <= 10.26G */
	unsigned r = bits_per_trio <= 5700000000ull ? 0 : bits_per_trio <= 7980000000ull ? 1 : 2;

	for (unsigned t = 0; t < 3; t++) {
		uint32_t b = trios[t][0], m = trios[t][1];

		if (r == 0) {
			if (!blk_put(csiphy, "CSIPHY", m + 0x34, 0x01, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x44, 0x22, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x6c, 0x25, true)) {
				return false;
			}
		} else {
			if (!blk_put(csiphy, "CSIPHY", m + 0x34, 0x03, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x44, 0xb2, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x6c, r == 1 ? 0x2d : 0x25, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x08, 0x05, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x00, 0x60, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x0c, r == 1 ? 0x08 : 0x0b, true)) {
				return false;
			}
		}
	}
	say("camera: CSIPHY %u v1.2.2 C-PHY rate row %u (%llu bit/s/trio)\n", hw->csiphy, r, bits_per_trio);
	return true;
}

static bool
csiphy_up(unsigned lanes, bool cphy, uint32_t lane_assign, unsigned settle, uint64_t bits_per_lane)
{
	static const uint8_t irq_masks[11] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	uint32_t lane_enable = 0;

	for (unsigned l = 0; l < lanes; l++, lane_assign >>= 4) {
		unsigned n = lane_assign & 0xf;

		if (n > (cphy ? 2u : 3u)) {
			give_up("invalid lane assignment");
			return false;
		}
		lane_enable |= cphy ? (1u << (2 * n + 1)) : ((1u << (2 * n)) | 0x80u);
	}
	/* csiphy_reset_reg_1_2_2 */
	wr(csiphy + 0x814, 0x00);
	spin_us(5000);
	wr(csiphy + 0x818, 0x00);
	wr(csiphy + 0x81c, 0x00);
	wr(csiphy + 0x800, 0x01);
	spin_us(1000);
	wr(csiphy + 0x800, 0x00);
	csiphy_running = true;
	/* csiphy_common_reg_1_2_2 */
	if (!blk_put(csiphy, "CSIPHY", 0x814, lane_enable, true) ||
	    !blk_put(csiphy, "CSIPHY", 0x818, 0x01, true) ||
	    !blk_put(csiphy, "CSIPHY", 0x81c, 0x02, true) ||
	    !blk_put(csiphy, "CSIPHY", 0x800, 0x02, true) ||
	    !blk_put(csiphy, "CSIPHY", 0x884, 0x01, true)) {
		return false;
	}
	if (!(cphy ? csiphy_v122_cphy(settle, bits_per_lane) : csiphy_v122_dphy(settle))) {
		return false;
	}
	for (unsigned i = 0; i < 11; i++) {
		wr(csiphy + 0x82c + 4 * i, irq_masks[i]);
		wr(csiphy + 0x858 + 4 * i, 0xff);
	}
	wr(csiphy + 0x828, 0x1);
	wr(csiphy + 0x828, 0x0);
	say("camera: CSIPHY %u v1.2.2 up: %u %s (lanes %#x, settle %u)\n",
	    hw->csiphy, lanes, cphy ? "C-PHY trios" : "D-PHY lanes", lane_enable, settle);
	return true;
}

static void
csiphy_down(void)
{
	if (!csiphy_running) {
		return;
	}
	wr(csiphy + 0x814, 0x00);
	spin_us(5000);
	wr(csiphy + 0x818, 0x00);
	wr(csiphy + 0x81c, 0x00);
	wr(csiphy + 0x800, 0x01);
	spin_us(1000);
	wr(csiphy + 0x800, 0x00);
	csiphy_running = false;
}

static void
show_paths(const char *when)
{
	say("camera: %s: CSID rx %#x pkts %u ecc %#x crc %u; RDI0 irq %#x sts %#x bytes %u/%u; "
	    "IFE irq %#x/%#x viol %#x; bus %#x/%#x/%#x err %#x; WM0 %#x/%#x\n",
	    when, rd(csid + CSID_CSI2_RX_IRQ_STATUS), rd(csid + CSID_CSI2_RX_PKTS),
	    rd(csid + CSID_CSI2_RX_ECC), rd(csid + CSID_CSI2_RX_CRC),
	    rd(csid + CSID_RDI0_IRQ_STATUS), rd(csid + CSID_RDI0_STATUS),
	    rd(csid + CSID_RDI0_BYTES_PING), rd(csid + CSID_RDI0_BYTES_PONG),
	    rd(ife + IFE_IRQ_STATUS0), rd(ife + IFE_IRQ_STATUS1), rd(ife + IFE_VIOLATION_STATUS),
	    rd(ife + BUS_IRQ_STATUS0), rd(ife + BUS_IRQ_STATUS1), rd(ife + BUS_IRQ_STATUS2),
	    rd(ife + BUS_COMP_ERROR), rd(ife + WM0_STATUS0), rd(ife + WM0_STATUS1));
}

static void
show_csiphy(const char *when)
{
	char line[200];
	int at = snprintf(line, sizeof(line), "camera: CSIPHY %u %s irqs:", hw->csiphy, when);

	for (unsigned i = 0; i < 11 && at < (int)sizeof(line) - 6; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", rd(csiphy + 0x8b0 + 4 * i) & 0xff);
	}
	say("%s\n", line);
}

static void
paths_down(void)
{
	if (tpg_running) {
		wr(csid + CSID_TPG_CTRL, 0);
		tpg_running = false;
	}
	if (csid_running) {
		wr(csid + CSID_RDI0_IRQ_MASK, 0);
		wr(csid + CSID_RDI0_CTRL, (rd(csid + CSID_RDI0_CTRL) & ~3u) | 2);
		wr(csid + CSID_RDI0_CFG0, rd(csid + CSID_RDI0_CFG0) & ~(1u << 31));
		wr(csid + CSID_CSI2_RX_CFG0, 0);
		csid_running = false;
	}
	if (ife_running) {
		wr(ife + WM0_CFG, 0);
		wr(ife + IFE_REG_UPDATE, 0x2);
		spin_us(1000);
		ife_running = false;
	}
}

static bool
titan_up(void)
{
	static vm_offset_t csiphys[4];

	if (csid == 0) {
		csid = ml_io_map(CSID_PHYS, 0x1000);
		ife = ml_io_map(IFE_PHYS, 0x4000);
	}
	if (csiphys[hw->csiphy] == 0) {
		csiphys[hw->csiphy] = ml_io_map(CSIPHY_PHYS(hw->csiphy), 0x1000);
	}
	csiphy = csiphys[hw->csiphy];
	if (!gdsc_is_on() && !gdsc_on()) {
		return false;
	}
	if (!titan_rails(true)) {
		give_up("RPMh rails failed");
		return false;
	}
	refgen_up();
	if (!fabia_pll_up(PLL0_OFF, 0x1fu, 0x4000u, "PLL0", &pll0_on) ||
	    !fabia_pll_up(PLL3_OFF, 0x38u, 0x4000u, "PLL3", &pll3_on)) {
		return false;
	}
	return clocks_up();
}

static void
titan_down(void)
{
	paths_down();
	smmu_down();
	clocks_down();
	fabia_pll_down(PLL3_OFF, "PLL3", &pll3_on);
	fabia_pll_down(PLL0_OFF, "PLL0", &pll0_on);
	refgen_down();
	if (rails_voted || vrm_ldoa4_voted || vrm_ldoc3_voted) {
		(void)titan_rails(false);
	}
}

/* ---- cam=3 & cam=4 single-shot capture into loader_recording ---------------------------------------- */

static bool
frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source)
{
	struct cam_header *h;
	uint32_t frame_bytes = stride * height;

	frames_bytes = round_page(CAM_HEADER_BYTES + (uint64_t)CAM_FRAMES * frame_bytes);
	if (keep != 0 && keep_bytes >= frames_bytes) {
		frames = keep;
		bzero((void *)frames, CAM_HEADER_BYTES);
	} else if (kmem_alloc_contig(kernel_map, &frames, frames_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u frames (%llu KB)\n", CAM_FRAMES, frames_bytes >> 10);
		return false;
	}
	h = (struct cam_header *)frames;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width;
	h->height = height;
	h->stride = stride;
	h->format = 1;
	h->bayer = 0;
	h->frame_bytes = frame_bytes;
	h->source = source;
	strlcpy(h->sensor, !source ? "CSID TPG" : hw->chip, sizeof(h->sensor));
	darwin_cache_flush(frames, frames + frames_bytes);
	loader_recording[0] = kvtophys(frames);
	loader_recording[1] = frames_bytes;
	loader_recording[2] = (uint64_t)frames;
	say("camera: %llu KB allocated at %#llx for loader\n", frames_bytes >> 10, loader_recording[0]);
	return true;
}

static void
capture_tpg(void)
{
	const uint32_t width = 1600, height = 1200, stride = RAW10_STRIDE(width);
	struct cam_header *h;

	if (!frames_alloc(width, height, stride, 0) || !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config(-1, 4, 0x3210, TPG_VC, width, height, false) ||
	    !ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, stride * height)) {
		titan_down();
		return;
	}
	show_paths("TPG configured");
	if (!tpg_start()) {
		titan_down();
		return;
	}
	h = (struct cam_header *)frames;
	for (unsigned ms = 0; ms < 2000; ms += 50) {
		wait_ms(50);
		if (rd(ife + BUS_IRQ_STATUS1) & 1) {
			h->frames = 1;
			say("camera: TPG WM0 done after %u ms\n", ms + 50);
			break;
		}
	}
	show_paths("TPG after");
	smmu_faults();
	titan_down();
	darwin_cache_flush(frames, frames + CAM_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(frames + CAM_HEADER_BYTES);

	say("camera: TPG bytes: %02x %02x %02x %02x %02x %02x %02x %02x ... (frames=%u)\n",
	    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], h->frames);
	darwin_cache_clean(frames, frames + CAM_HEADER_BYTES);
}

static void
capture_sensor(void)
{
	uint32_t mode_n = ~0u, settle = 0, wanted = 8, pattern = 0;
	char res[8];

	if (!ctab_load()) {
		return;
	}
	/* cam_mode=N: sensor mode index for cam=4/5 (default: per-sensor default_mode) */
	if (!PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n)) || mode_n >= ctab->modes) {
		mode_n = hw->default_mode < ctab->modes ? hw->default_mode : 0;
	}
	const struct ctab_mode *mode = &ctab_modes[mode_n];
	uint32_t width = mode->width, height = mode->height, stride = RAW10_STRIDE(width);
	uint64_t rate = (uint64_t)mode->pixel_clock * 10 / (mode->lanes ? mode->lanes : 1);

	snprintf(res, sizeof(res), "res%u", mode_n);
	/* cam_frames=N: number of frames to capture in cam=4 (1..120, default 8) */
	(void)PE_parse_boot_argn("cam_frames", &wanted, sizeof(wanted));
	wanted = wanted < 1 ? 1 : wanted > 120 ? 120 : wanted;
	/* cam_settle=N: override CSIPHY settle_cnt for cam=4 */
	if (!PE_parse_boot_argn("cam_settle", &settle, sizeof(settle)) || settle == 0) {
		settle = mode->settle;
	}
	say("camera: capture %s mode %u: %ux%u (%u %s, %llu bps, settle %u)\n",
	    hw->name, mode_n, width, height, mode->lanes, mode->cphy ? "C-PHY" : "D-PHY", rate, settle);
	if (!frames_alloc(width, height, stride, 1)) {
		return;
	}
	if (!power_up() || !read_chip_id() || !sensor_table("init") || !sensor_table(res) ||
	    !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config((int)hw->csiphy, mode->lanes, ctab->lane_assign & ((1u << (4 * mode->lanes)) - 1),
	    0, width, height, mode->cphy != 0) ||
	    !ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, stride * height) ||
	    !csiphy_up(mode->lanes, mode->cphy != 0, ctab->lane_assign, settle, rate)) {
		csiphy_down();
		titan_down();
		return;
	}
	show_paths("sensor configured");
	struct cam_header *h = (struct cam_header *)frames;
	/* cam_pattern=1: enable sensor internal test pattern in cam=4 */
	(void)PE_parse_boot_argn("cam_pattern", &pattern, sizeof(pattern));
	h->bayer = pattern ? hw->pattern_bayer : hw->bayer;
	if ((pattern == 0 || sensor_table("tpgon")) && sensor_table("on")) {
		for (unsigned ms = 0, done = 0; ms < 5000 && done < wanted; ms += 2) {
			sensor_delay(2000);
			if (!(rd(ife + BUS_IRQ_STATUS1) & 1)) {
				continue;
			}
			done++;
			if (done <= 3 || done == wanted) {
				say("camera: frame %u written (%u ms)\n", done, ms + 2);
			}
			blk_put(ife, "IFE", BUS_IRQ_CLEAR1, 1, false);
			blk_put(ife, "IFE", BUS_IRQ_GLOBAL_CLEAR, 1, false);
			if (done < wanted) {
				blk_put(ife, "IFE", WM0_IMAGE_ADDR,
				    (uint32_t)(FRAME_ADDRESSES + CAM_HEADER_BYTES + (uint64_t)(done & 1) * stride * height), false);
				blk_put(ife, "IFE", IFE_REG_UPDATE, 0x2, false);
			}
			h->frames = done < CAM_FRAMES ? done : CAM_FRAMES;
			h->last = (done - 1) & 1;
		}
		show_paths("sensor after");
		show_csiphy("after");
		(void)sensor_table("off");
	}
	smmu_faults();
	csiphy_down();
	titan_down();
	darwin_cache_flush(frames, frames + CAM_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(frames + CAM_HEADER_BYTES);

	say("camera: first bytes: %02x %02x %02x %02x %02x %02x %02x %02x ... (frames=%u)\n",
	    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], h->frames);
	darwin_cache_clean(frames, frames + CAM_HEADER_BYTES);
}

/* ---- cam=5: /dev/darwin-camera live streaming ------------------------------------------------------- */

#define RING                    3
#define PLACE_SPARE             (256u << 10)
#define IDLE_MS                 1000
#define FRAME_TIMEOUT_MS        1500
#define EXPOSURE_MARGIN         40
#define FRAME_LINES_MAX         0xfff0
#define RDI0_SOF                (1u << 27)
#define WM0_DONE                1u
#define DARWIN_MOST_PIXELS      17000000ull
#define DARWIN_MOST_FPS_MILLI   61000u

enum { PLACE_FREE, PLACE_WRITING, PLACE_READY, PLACE_READING, PLACE_QUEUED };

static LCK_GRP_DECLARE(darwin_lck_grp, "miatoll-camera");
static LCK_MTX_DECLARE(darwin_lock, &darwin_lck_grp);
static LCK_MTX_DECLARE(keep_lock, &darwin_lck_grp);

static struct {
	uint8_t         state;
	uint64_t        sequence, time;
	uint32_t        exposure_lines, gain, frame_lines;
} place[RING];

static vm_offset_t ring;
static uint64_t ring_bytes, ring_tables_bytes, ring_place_bytes;
static uint32_t ring_frame_bytes, darwin_odd_frames;
static const struct ctab_mode *darwin_mode;
static uint32_t darwin_mode_n, darwin_line_ns;
static volatile bool darwin_open, darwin_streaming, darwin_wanted;
#define DARWIN_OPEN_CHANNEL     ((void *)(uintptr_t)&darwin_open)
static uint64_t darwin_last_read, darwin_given, darwin_frames_done, darwin_writes_late;
static uint32_t darwin_readers, darwin_longest_lines;
static struct { uint32_t lines, gain, frame_lines; bool pending; uint32_t focus; bool focus_pending; } darwin_ask;
static struct { uint32_t lines, gain, frame_lines; uint64_t from; } darwin_now, darwin_next;
static volatile unsigned darwin_switch_to;
static uint32_t darwin_switch_mode;
static bool darwin_sensor_on, camdev_made;
static uint32_t cam_flip_mask;

static uint64_t
darwin_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
exposure_limits(uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t shortest = darwin_mode->frame_length;

	*gain = *gain < hw->gain_unity ? hw->gain_unity : *gain > hw->gain_max ? hw->gain_max : *gain;
	*lines = *lines < 4 ? 4 : *lines > FRAME_LINES_MAX - EXPOSURE_MARGIN ? FRAME_LINES_MAX - EXPOSURE_MARGIN : *lines;
	if (*frame_lines == 0) {
		*frame_lines = *lines + EXPOSURE_MARGIN > shortest ? *lines + EXPOSURE_MARGIN : shortest;
	}
	*frame_lines = *frame_lines < shortest ? shortest : *frame_lines > FRAME_LINES_MAX ? FRAME_LINES_MAX : *frame_lines;
	if (*lines > *frame_lines - EXPOSURE_MARGIN) {
		*lines = *frame_lines - EXPOSURE_MARGIN;
	}
}

static bool
exposure_write(uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	bool ok;

	if (hw->regs == REGS_SMIA) {
		ok = sensor_table("holdon") &&
		    sensor_write(0x0340, (uint16_t)frame_lines, true) &&
		    sensor_write(0x0202, (uint16_t)lines, true) &&
		    sensor_write(0x0204, (uint16_t)gain, true) &&
		    sensor_table("holdoff");
	} else {
		ok = sensor_table("holdon") &&
		    sensor_write(0x380e, (uint16_t)(frame_lines >> 8), false) &&
		    sensor_write(0x380f, (uint16_t)(frame_lines & 0xff), false) &&
		    sensor_write(0x3500, (uint16_t)((lines >> 16) & 0xf), false) &&
		    sensor_write(0x3501, (uint16_t)((lines >> 8) & 0xff), false) &&
		    sensor_write(0x3502, (uint16_t)(lines & 0xff), false) &&
		    sensor_write(0x3508, (uint16_t)((gain >> 8) & 0x1f), false) &&
		    sensor_write(0x3509, (uint16_t)(gain & 0xff), false) &&
		    sensor_table("holdoff");
	}
	if (!ok) {
		give_up("exposure write NACK");
		return false;
	}
	return true;
}

static bool
ring_alloc(uint32_t frame_bytes)
{
	ring_frame_bytes = frame_bytes;
	ring_place_bytes = round_page(frame_bytes) + PLACE_SPARE;
	ring_bytes = RING * ring_place_bytes;
	if (kmem_alloc(kernel_map, &ring, ring_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u ring frames (%llu KB)\n", RING, ring_bytes >> 10);
		ring = 0;
		return false;
	}
	darwin_cache_flush(ring, ring + ring_bytes);
	frames = ring;
	frames_bytes = ring_bytes;
	ring_tables_bytes = (2 + ((ring_bytes + 0x1fffff) >> 21)) * 4096;
	return true;
}

static void
ring_free(void)
{
	lck_mtx_lock(&darwin_lock);
	while (darwin_readers > 0) {
		(void)msleep(&darwin_readers, &darwin_lock, PZERO, "miatoll-cam-rd", NULL);
	}
	lck_mtx_unlock(&darwin_lock);
	if (page_tables != 0) {
		kmem_free(kernel_map, page_tables, ring_tables_bytes);
		page_tables = 0;
	}
	if (ring != 0) {
		kmem_free(kernel_map, ring, ring_bytes);
		ring = 0;
	}
	frames = 0;
	frames_bytes = 0;
}

static void
darwin_stop(const char *why)
{
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	if (!broken && darwin_sensor_on) {
		(void)sensor_table("off");
	}
	darwin_sensor_on = false;
	af_down();
	if (csid_running || ife_running) {
		show_paths("stop");
	}
	smmu_faults();
	csiphy_down();
	titan_down();
	power_down();
	ring_free();
	say("camera: %s stopped (%s): %llu done, %llu given, %llu late\n",
	    hw->name, why, darwin_frames_done, darwin_given, darwin_writes_late);
}

static bool
place_written(int writing, int next)
{
	if (next < 0 || place[writing].state != PLACE_WRITING) {
		return false;
	}
	place[writing].state = PLACE_READY;
	place[writing].sequence = darwin_frames_done;
	place[writing].time = mach_absolute_time();
	place[writing].exposure_lines = darwin_now.lines;
	place[writing].gain = darwin_now.gain;
	place[writing].frame_lines = darwin_now.frame_lines;
	return true;
}

static void
place_started(int *writing, int *next)
{
	if (*next >= 0) {
		*writing = *next;
		*next = -1;
	} else {
		darwin_writes_late++;
	}
	if (place[*writing].state != PLACE_READING) {
		place[*writing].state = PLACE_WRITING;
	}
	for (int i = 0; i < RING; i++) {
		int c = (*writing + 1 + i) % RING;

		if (c != *writing && place[c].state != PLACE_READING && (*next < 0 || place[c].sequence < place[*next].sequence)) {
			*next = c;
		}
	}
	if (*next >= 0) {
		place[*next].state = PLACE_QUEUED;
	}
}

static bool
darwin_start(void)
{
	char res[8];
	uint32_t lines, gain, frame_lines;

	snprintf(res, sizeof(res), "res%u", darwin_mode_n);
	darwin_frames_done = darwin_given = darwin_writes_late = darwin_odd_frames = 0;
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return false;
	}
	if (!power_up() || !read_chip_id() || !sensor_table("init") || !sensor_table(res) ||
	    !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config((int)hw->csiphy, darwin_mode->lanes,
	    ctab->lane_assign & ((1u << (4 * darwin_mode->lanes)) - 1), 0,
	    darwin_mode->width, darwin_mode->height, darwin_mode->cphy != 0) ||
	    !ife_config(FRAME_ADDRESSES, 0) ||
	    !csiphy_up(darwin_mode->lanes, darwin_mode->cphy != 0, ctab->lane_assign, darwin_mode->settle,
	    (uint64_t)darwin_mode->pixel_clock * 10 / darwin_mode->lanes)) {
		return false;
	}
	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
		place[i].sequence = 0;
	}
	place[0].state = PLACE_WRITING;
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	lck_mtx_unlock(&darwin_lock);
	exposure_limits(&lines, &gain, &frame_lines);
	darwin_sensor_on = true;
	if (!sensor_table("on") || !exposure_write(lines, gain, frame_lines)) {
		return false;
	}
	af_up(true);
	darwin_now.lines = darwin_next.lines = lines;
	darwin_now.gain = darwin_next.gain = gain;
	darwin_now.frame_lines = darwin_next.frame_lines = frame_lines;
	darwin_next.from = 0;
	say("camera: streaming %s mode %u (%ux%u, exp %u, gain %#x, vts %u)\n",
	    hw->name, darwin_mode_n, darwin_mode->width, darwin_mode->height, lines, gain, frame_lines);
	return true;
}

static bool darwin_started;
static unsigned darwin_started_sensor;
static uint32_t darwin_started_mode;

static bool
darwin_session(void)
{
	int writing = 0, next = 0;
	uint64_t last_frame;

	if (!darwin_start()) {
		darwin_stop("start failed");
		return broken;
	}
	darwin_started = true;
	darwin_started_sensor = hw_index;
	darwin_started_mode = darwin_mode_n;
	darwin_longest_lines = darwin_now.frame_lines;
	last_frame = darwin_ms();
	blk_put(ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);

	while (!broken && darwin_open && darwin_switch_to == 0) {
		wait_ms(1);
		uint64_t now = darwin_ms();
		uint32_t top = rd(ife + IFE_IRQ_STATUS0);
		uint32_t bus = rd(ife + BUS_IRQ_STATUS1);

		if (!(top & RDI0_SOF) && !(bus & WM0_DONE)) {
			if (now - last_frame > MAX(FRAME_TIMEOUT_MS,
			    2 * (uint64_t)darwin_longest_lines * darwin_line_ns / 1000000)) {
				show_paths("frame timeout");
				show_csiphy("timeout");
				give_up("no frame received in time");
				break;
			}
			if (now - darwin_last_read > IDLE_MS) {
				break;
			}
			continue;
		}
		blk_put(ife, "IFE", IFE_IRQ_CLEAR0, top & RDI0_SOF, false);
		blk_put(ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
		blk_put(ife, "IFE", BUS_IRQ_CLEAR1, bus & WM0_DONE, false);
		blk_put(ife, "IFE", BUS_IRQ_GLOBAL_CLEAR, 1, false);
		lck_mtx_lock(&darwin_lock);
		if (bus & WM0_DONE) {
			uint32_t ping = rd(csid + CSID_RDI0_BYTES_PING), pong = rd(csid + CSID_RDI0_BYTES_PONG);
			uint32_t data = darwin_mode->width * 10 / 8 * darwin_mode->height;

			last_frame = now;
			darwin_frames_done++;
			if ((ping != data || (pong != data && darwin_frames_done > 1)) && darwin_odd_frames++ < 6) {
				say("camera: frame %llu bytes %u/%u (expected %u)\n", darwin_frames_done, ping, pong, data);
			}
			if (darwin_frames_done >= darwin_next.from && darwin_next.from != 0) {
				darwin_now = darwin_next;
				darwin_next.from = 0;
				darwin_longest_lines = darwin_now.frame_lines;
			}
			(void)place_written(writing, next);
		}
		if (top & RDI0_SOF) {
			place_started(&writing, &next);
			if (next >= 0) {
				blk_put(ife, "IFE", WM0_IMAGE_ADDR,
				    (uint32_t)(FRAME_ADDRESSES + (uint64_t)next * ring_place_bytes), false);
				blk_put(ife, "IFE", IFE_REG_UPDATE, 0x2, false);
			}
		}
		bool ask = (bus & WM0_DONE) && darwin_ask.pending;
		bool focus = (bus & WM0_DONE) && darwin_ask.focus_pending;
		uint32_t lines = darwin_ask.lines, gain = darwin_ask.gain, frame_lines = darwin_ask.frame_lines;
		uint32_t position = darwin_ask.focus;

		darwin_ask.pending = darwin_ask.pending && !ask;
		darwin_ask.focus_pending = darwin_ask.focus_pending && !focus;
		lck_mtx_unlock(&darwin_lock);
		if (focus) {
			af_move(position);
		}
		if (bus & WM0_DONE) {
			wakeup(&darwin_frames_done);
		}
		if (ask) {
			exposure_limits(&lines, &gain, &frame_lines);
			if (lines != darwin_now.lines || gain != darwin_now.gain || frame_lines != darwin_now.frame_lines) {
				if (!exposure_write(lines, gain, frame_lines)) {
					break;
				}
				darwin_next.lines = lines;
				darwin_next.gain = gain;
				darwin_next.frame_lines = frame_lines;
				darwin_next.from = darwin_frames_done + 2;
				darwin_longest_lines = MAX(darwin_longest_lines, frame_lines);
			}
		}
		if ((bus & WM0_DONE) && darwin_frames_done % 30 == 0) {
			uint32_t fsr = rd(smmu_context + SMMU_CB_FSR);

			if (fsr & SMMU_FSR_ALL) {
				smmu_faults();
				give_up("SMMU fault during stream");
				break;
			}
			if (darwin_frames_done == 30 || darwin_frames_done % 900 == 0) {
				show_paths("streaming");
			}
		}
	}
	darwin_stop(broken ? "fault" : !darwin_open ? "closed" : darwin_switch_to != 0 ? "switch" : "idle");
	return true;
}

static bool
darwin_select(unsigned index, uint32_t mode_n)
{
	select_sensor(index);
	find_pins();
	if (!ctab_load()) {
		return false;
	}
	if (mode_n >= ctab->modes) {
		mode_n = hw->default_mode < ctab->modes ? hw->default_mode : 0;
	}
	const struct ctab_mode *o = &ctab_modes[mode_n];

	if ((uint64_t)o->width * o->height > DARWIN_MOST_PIXELS || o->fps_milli > DARWIN_MOST_FPS_MILLI ||
	    o->lanes < 1 || o->lanes > (o->cphy ? 3u : 4u) || o->data_type != RAW10_DT ||
	    o->width % 4 != 0 || o->fps_milli == 0 || o->frame_length == 0) {
		say("camera: %s mode %u (%ux%u @ %u.%03u fps) unusable\n",
		    hw->name, mode_n, o->width, o->height, o->fps_milli / 1000, o->fps_milli % 1000);
		return false;
	}
	darwin_mode_n = mode_n;
	darwin_mode = o;
	darwin_line_ns = (uint32_t)(1000000000000ull / ((uint64_t)o->fps_milli * o->frame_length));
	darwin_ask.lines = o->frame_length - EXPOSURE_MARGIN;
	darwin_ask.gain = 4 * hw->gain_unity;
	darwin_ask.frame_lines = 0;
	say("camera: /dev/darwin-camera selected %s mode %u (%ux%u)\n", hw->name, mode_n, o->width, o->height);
	return true;
}

static int
camdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (broken) {
		return EIO;
	}
	darwin_open = true;
	return 0;
}

static int
camdev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_open = false;
	darwin_wanted = false;
	wakeup(DARWIN_OPEN_CHANNEL);
	return 0;
}

static int
camdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_frame f;
	uint64_t since = darwin_ms();
	int b = -1, error = 0;

	lck_mtx_lock(&darwin_lock);
	darwin_last_read = darwin_ms();
	if (!darwin_streaming && !darwin_wanted) {
		darwin_wanted = true;
		wakeup(DARWIN_OPEN_CHANNEL);
	}
	for (;;) {
		if (broken) {
			lck_mtx_unlock(&darwin_lock);
			return EIO;
		}
		b = -1;
		for (int i = 0; i < RING; i++) {
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given &&
			    (b < 0 || place[i].sequence > place[b].sequence)) {
				b = i;
			}
		}
		if (b >= 0) {
			break;
		}
		if (darwin_ms() - since > (darwin_streaming ? 3000u : 15000u)) {
			lck_mtx_unlock(&darwin_lock);
			return EAGAIN;
		}
		if (!darwin_streaming && !darwin_wanted) {
			darwin_wanted = true;
			wakeup(DARWIN_OPEN_CHANNEL);
		}
		struct timespec ts = { 0, 100 * NSEC_PER_MSEC };
		error = msleep(&darwin_frames_done, &darwin_lock, PZERO | PCATCH, "miatoll-cam", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&darwin_lock);
			return error;
		}
		darwin_last_read = darwin_ms();
	}
	place[b].state = PLACE_READING;
	darwin_given = place[b].sequence;
	darwin_readers++;
	vm_offset_t at = ring + (uint64_t)b * ring_place_bytes;
	uint32_t frame_bytes = ring_frame_bytes;

	bzero(&f, sizeof(f));
	memcpy(f.magic, DARWIN_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = darwin_mode->width;
	f.height = darwin_mode->height;
	f.stride = RAW10_STRIDE(darwin_mode->width);
	f.format = 1;
	f.bayer = hw->bayer;
	f.black = 64;
	f.sequence = place[b].sequence;
	f.time = place[b].time;
	f.exposure_lines = place[b].exposure_lines;
	f.line_ns = darwin_line_ns;
	f.gain = place[b].gain;
	f.gain_unity = hw->gain_unity;
	f.gain_max = hw->gain_max;
	f.frame_lines = place[b].frame_lines;
	f.frame_lines_min = darwin_mode->frame_length;
	f.frame_lines_max = FRAME_LINES_MAX;
	f.margin = EXPOSURE_MARGIN;
	f.sensor = hw_index;
	f.focus = af_position;
	strlcpy(f.chip, hw->chip, sizeof(f.chip));
	f.upside_down = hw->upside_down ^ ((cam_flip_mask >> hw_index) & 1u);
	f.darwin_back = DARWIN_BACK_INDEX;
	f.darwin_front = DARWIN_FRONT_INDEX;
	lck_mtx_unlock(&darwin_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes, (uint64_t)uio_resid(uio));

		darwin_cache_flush(at, at + n);
		error = uiomove((caddr_t)at, (int)n, uio);
	}
	lck_mtx_lock(&darwin_lock);
	if (place[b].state == PLACE_READING) {
		place[b].state = PLACE_READY;
	}
	darwin_last_read = darwin_ms();
	if (--darwin_readers == 0) {
		wakeup(&darwin_readers);
	}
	lck_mtx_unlock(&darwin_lock);
	return error;
}

static int
keep_picture(const struct darwin_camera_command *c, struct uio *uio)
{
	uint64_t want = round_page(CAM_HEADER_BYTES + (uint64_t)c->bytes);

	if (c->bytes == 0 || c->d < 1 || c->d > 3 || (uint64_t)c->c * c->b > (uint64_t)c->bytes * 2) {
		return EINVAL;
	}
	if (keep == 0 || keep_bytes < want) {
		return ENOSPC;
	}
	lck_mtx_lock(&keep_lock);
	struct cam_header *h = (struct cam_header *)keep;

	bzero(h, CAM_HEADER_BYTES);
	memcpy(h->magic, "RWCAM001", 8);
	h->width = c->a;
	h->height = c->b;
	h->stride = c->c;
	h->format = c->d;
	h->bayer = c->d == 1 ? hw->bayer : 0;
	h->frame_bytes = c->bytes;
	h->source = 2;
	strlcpy(h->sensor, "Darwin", sizeof(h->sensor));
	int error = uiomove((caddr_t)(keep + CAM_HEADER_BYTES), (int)MIN((uint64_t)c->bytes, (uint64_t)uio_resid(uio)), uio);

	h->frames = error == 0 ? 1 : 0;
	darwin_cache_clean(keep, keep + want);
	loader_recording[0] = kvtophys(keep);
	loader_recording[1] = want;
	loader_recording[2] = (uint64_t)keep;
	lck_mtx_unlock(&keep_lock);
	return error;
}

static int
camdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;
	}
	if (c.command == DARWIN_CAMERA_EXPOSURE) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.lines = c.a;
		darwin_ask.gain = c.b;
		darwin_ask.frame_lines = c.c;
		darwin_ask.pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == DARWIN_CAMERA_KEEP) {
		return keep_picture(&c, uio);
	}
	if (c.command == DARWIN_CAMERA_FOCUS) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.focus = c.a;
		darwin_ask.focus_pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == DARWIN_CAMERA_SENSOR) {
		if (c.a >= SENSOR_COUNT) {
			return EINVAL;
		}
		lck_mtx_lock(&darwin_lock);
		if (darwin_streaming && hw_index == c.a && (c.b == ~0u || c.b == darwin_mode_n)) {
			lck_mtx_unlock(&darwin_lock);
			return 0;
		}
		darwin_switch_mode = c.b;
		darwin_switch_to = c.a + 1;
		lck_mtx_unlock(&darwin_lock);
		wakeup(DARWIN_OPEN_CHANNEL);
		return 0;
	}
	return EINVAL;
}

static const struct cdevsw camdev_cdevsw = {
	.d_open = camdev_open, .d_close = camdev_close, .d_read = camdev_read, .d_write = camdev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0,
};

static void
camdev_make(void)
{
	int major = cdevsw_add(-1, &camdev_cdevsw);

	camdev_made = major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-camera") != NULL;
}

static void
serve_darwin(void)
{
	uint32_t mode_n = ~0u;

	if (!camdev_made) {
		say("camera: /dev/darwin-camera failed to create\n");
		return;
	}
	(void)PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n));
	if (!darwin_select(hw_index, mode_n) && (mode_n == ~0u || !darwin_select(hw_index, ~0u))) {
		give_up("initial sensor/mode unusable");
		return;
	}
	while (!broken) {
		lck_mtx_lock(&darwin_lock);
		while (!broken && !(darwin_open && darwin_wanted) && darwin_switch_to == 0) {
			(void)msleep(DARWIN_OPEN_CHANNEL, &darwin_lock, PZERO, "miatoll-cam-idle", NULL);
		}
		unsigned to = darwin_switch_to;

		darwin_switch_to = 0;
		lck_mtx_unlock(&darwin_lock);
		if (broken) {
			break;
		}
		if (to != 0) {
			unsigned was_sensor = hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (!darwin_select(to - 1, darwin_switch_mode)) {
				say("camera: sensor %u unusable, reverting to %u\n", to - 1, was_sensor);
				if (!darwin_select(was_sensor, was_mode)) {
					give_up("cannot select sensor");
					break;
				}
			}
			continue;
		}
		lck_mtx_lock(&darwin_lock);
		darwin_wanted = false;
		lck_mtx_unlock(&darwin_lock);
		if (!darwin_session()) {
			if (broken || leaving) {
				break;
			}
			say("camera: %s session start failed; retrying once after settle\n", hw->name);
			wait_ms(30);
			if (!darwin_open || darwin_switch_to != 0) {
				continue;
			}
			if (darwin_session()) {
				continue;
			}
			unsigned was_sensor = hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (darwin_started && (darwin_started_sensor != was_sensor || darwin_started_mode != was_mode)) {
				say("camera: sensor %u failed to start, reverting to %u\n", was_sensor, darwin_started_sensor);
				if (darwin_select(darwin_started_sensor, darwin_started_mode)) {
					continue;
				}
			}
			/* Keep serve_darwin alive instead of permanently bricking /dev/darwin-camera */
			say("camera: %s start failed twice; waiting before next request\n", hw->name);
			wait_ms(250);
		}
	}
}

/* ---- cam=1 diagnostics and thread ------------------------------------------------------------------- */

static void
look(void)
{
	say("camera: GCC ahb %#x xo %#x hf_axi %#x tbu_hf0 %#x; CamCC titan_gdsc %#x cfg %#x PLL0 %#x PLL3 %#x\n",
	    rd(gcc + GCC_CAMERA_AHB_CBCR), rd(gcc + GCC_CAMERA_XO_CBCR), rd(gcc + GCC_CAMERA_HF_AXI_CBCR),
	    rd(gcc + 0x7d040), rd(camcc + TITAN_TOP_GDSCR), rd(camcc + TITAN_TOP_CFG_GDSCR),
	    rd(camcc + PLL0_OFF + FABIA_MODE), rd(camcc + PLL3_OFF + FABIA_MODE));
	show_pin(hw->mclk_pin, "MCLK");
	show_pin(hw->sda, "CCI SDA");
	show_pin(hw->scl, "CCI SCL");
	show_pin(hw->reset, "RESET");
	if (hw->vdig_gpio) {
		show_pin(hw->vdig_gpio, "VDIG");
	}
	if (hw->custom2_gpio && hw->custom2_gpio != hw->vdig_gpio) {
		show_pin(hw->custom2_gpio, "CUSTOM2");
	}
	show_pgpios();
	if (refgen == 0) {
		refgen = ml_io_map(REFGEN_PHYS, 0x1000);
	}
	say("camera: refgen bg %#x bias %#x\n", rd(refgen + REFGEN_BG_CTRL), rd(refgen + REFGEN_BIAS_EN));
	uint16_t lvls[16];
	unsigned cnt = 0;
	const char *names[] = { "cx.lvl", "mx.lvl", "ldoa13", "ldoa4", "ldoc3", "bobc1", "smpa5", "smpc8" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		uint32_t addr = rpmh_resource(names[i], lvls, 16, &cnt);

		say("camera: RPMh %-7s addr %#x (%u lvls)\n", names[i], addr, cnt);
	}
	uint32_t scr0 = rd(smmu + SMMU_SCR0), idr0 = rd(smmu + SMMU_IDR0), idr1 = rd(smmu + SMMU_IDR1);
	unsigned free_smr = 0, used_ctx = 0;
	bool used[256] = { false };

	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
		} else {
			free_smr++;
		}
	}
	for (unsigned c = 0; c < (idr1 & 0xff); c++) {
		used_ctx += used[c];
	}
	say("camera: SMMU scr0 %#x, %u free SMRs, %u/%u ctx free\n", scr0, free_smr, (idr1 & 0xff) - used_ctx, idr1 & 0xff);
}

static void
camera_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t secs = 12;
	char which[16] = "";
	bool specific = false;

	/* cam_after=S: seconds to wait after boot before initializing SM7125 CamSS (default 12) */
	(void)PE_parse_boot_argn("cam_after", &secs, sizeof(secs));
	/* cam_flip=MASK: bitmask XOR'd with per-sensor upside_down orientation flag */
	(void)PE_parse_boot_argn("cam_flip", &cam_flip_mask, sizeof(cam_flip_mask));
	if (level == 5) {
		camdev_make();
	}
	select_sensor(DARWIN_BACK_INDEX);
	/* cam_sensor=NAME: select sensor (wide, front, ultra, macro) for cam=2/4/5 */
	if (PE_parse_boot_arg_str("cam_sensor", which, sizeof(which))) {
		for (unsigned i = 0; i < SENSOR_COUNT; i++) {
			if (strncmp(which, sensors[i].name, strlen(which)) == 0 &&
			    (sensors[i].name[strlen(which)] == ' ' || sensors[i].name[strlen(which)] == '\0')) {
				select_sensor(i);
				specific = true;
			}
		}
	}
	wait_ms(secs * 1000);
	tlmm_west  = ml_io_map(TLMM_WEST_PHYS, TLMM_TILE_SIZE);
	tlmm_north = ml_io_map(TLMM_NORTH_PHYS, TLMM_TILE_SIZE);
	tlmm_south = ml_io_map(TLMM_SOUTH_PHYS, TLMM_TILE_SIZE);
	gcc        = ml_io_map(GCC_PHYS, 0x90000);
	camcc      = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	rsc        = ml_io_map(RSC_PHYS, 0x10000);
	smmu       = ml_io_map(SMMU_PHYS, 0x1000);
	if (!darwin_spmi_map(&arb)) {
		say("camera: SPMI arbiter version %#x unsupported\n", arb.version);
		arb.channels = 0;
	}
	pgpios_find();
	find_pins();
	say("camera: miatoll cam=%u (%s)\n", level, hw->name);
	look();

	if (level == 2) {
		unsigned from = specific ? hw_index : 0;
		unsigned to = specific ? hw_index + 1 : SENSOR_COUNT;

		for (unsigned i = from; i < to; i++) {
			broken = false;
			select_sensor(i);
			find_pins();
			say("camera: probing sensor %u: %s\n", i, hw->name);
			if (ctab_load() && power_up()) {
				(void)read_chip_id();
			}
			power_down();
		}
	} else if (level == 3) {
		capture_tpg();
		power_down();
	} else if (level == 4) {
		capture_sensor();
		power_down();
	} else if (level == 5) {
		serve_darwin();
		power_down();
	}
	say("camera: miatoll done\n");
	thread_terminate(current_thread());
}

void
miatoll_camera_init(void)
{
	thread_t thread;

	if (!darwin_is_miatoll()) {
		return;
	}
	/* cam=N: SM7125 CamSS bring-up level (1 look, 2 probe IDs, 3 CSID TPG, 4 raw capture, 5 /dev/darwin-camera) */
	if (!PE_parse_boot_argn("cam", &level, sizeof(level)) || level == 0) {
		return;
	}
	level = level > 5 ? 5 : level;
	if (level >= 3) {
		uint32_t keep_mb = level == 4 ? 42 : 28;

		/* cam_keep_mb=N: contiguous megabytes reserved at boot for cam=3/4/5 frame recording (0..64) */
		(void)PE_parse_boot_argn("cam_keep_mb", &keep_mb, sizeof(keep_mb));
		keep_bytes = (uint64_t)(keep_mb > 64 ? 64 : keep_mb) << 20;
		if (keep_bytes != 0 && kmem_alloc_contig(kernel_map, &keep, keep_bytes, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			say("camera: no %u MB contig keep buffer\n", keep_mb);
			keep = 0;
			keep_bytes = 0;
		}
	}
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
miatoll_camera_quiesce(void)
{
	if (level < 2 || tlmm_south == 0) {
		return;
	}
	leaving = true;
	broken = false;
	csiphy_down();
	titan_down();
	af_down();
	power_down();
}
