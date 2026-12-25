/*
 * The top earpiece of the Redmi Note 9 Pro / 9S family (miatoll, SM7125): the Qualcomm WCD9375 codec's
 * EAR output driven through Bolero's RX_MACRO (RX0 -> RX INT0 -> HPHL_OUT) and SoundWire (swr1 for RX
 * audio data, swr2 for WCD9375 control registers), fed by the audio DSP's RX_CDC_DMA_RX_0 port (0xb030)
 * simultaneously with the bottom TAS2562 speaker on TERTIARY_MI2S_RX (0x1004) for stereo playback
 * (board/sound.c: left channel FL on the top earpiece, right channel FR on the bottom speaker).
 *
 * Every address, pin, supply, SoundWire port parameter and codec register sequence comes from the phone's
 * live device tree and its LineageOS/Qualcomm SM6250 techpack/audio/4.0 drivers (wcd937x.c, wcd-clsh.c,
 * rx-macro.c, tx-macro.c, bolero-clk-rsc.c, swr-mstr-ctrl.c, kona-port-config.h, pinctrl-lpi.c):
 *
 *   - supplies (RPMh VRM): ldoa10 (pm6150_l10, 1800 mV, cdc-vdd-ldo-rxtx & cdc-vddpx-1) and ldoa15
 *     (pm6150_l15, 1800 mV, cdc-vdd-buck, on-demand in Android, needs >= 200 us after enable)
 *   - reset pin: GPIO 58 of the TLMM's west tile (0x03500000), 16 mA, no pull, low then high
 *   - LPASS votes and clocks (AFE): LPASS_HW_MACRO_BLOCK (3), LPASS_HW_DCODEC_BLOCK (4), TX_CORE_CLK
 *     (0x30c, 19.2 MHz) and TX_NPL_CLK (0x30d, 19.2 MHz) -- rx_macro's default-clk-id is 0 (TX_CORE_CLK)
 *     for 48 kHz playback
 *   - LPASS pins (LPI 0x627c0000, slew 0x6295a000): TX SWR GPIO 0 (clk), 1, 2, 14 (data); RX SWR GPIO 3
 *     (clk), 4, 5 (data); func 1, 10 mA, slew 3, clock no pull, data bus-hold (keeper)
 *   - Bolero macros: VA_MACRO (0x62770000, fs-gen), TX_MACRO (0x62620000), RX_MACRO (0x62600000,
 *     RX_START_OFFSET already subtracted so offsets are 0x000..0xf8c)
 *   - SoundWire masters (SWRM 1.5.1): swr2 TX master (0x62630000, slave wcd937x-tx-slave 0x000a01170223,
 *     carries all WCD9375 control registers 0x3000..0x34cf) and swr1 RX master (0x62610000, slave
 *     wcd937x-rx-slave 0x000a01170224, carries HPH_L DP0 on master port 1 and CLSH DP1 on master port 2)
 *   - WCD9375 Class-H (CLS_H_HIFI) + RDAC3 (RX1) + EAR PA (+6 dB max analog), digital volume via Bolero
 *     RX0_VOL_CTL (+0x414, clamped <= +18 dB), protected upstream by board/guard.c (200 Hz HPF + thermal
 *     RMS + peak limiter).
 *
 * Fault isolation: any failure during prepare rolls back cleanly and returns false so board/sound.c falls
 * back to mono playback on the bottom TAS2562 speaker; any failure during playback pulls gpio58 low and
 * disables the earpiece alone without silencing the bottom speaker.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/board/audio.h>

#include "kernel.h"
#include "board.h"
#include "miatoll.h"
#include "log.h"

static volatile bool leaving;

DARWIN_DEFINE_SAY(!leaving)

#define DARWIN_MMIO_EXACT
#include "mmio.h"
#include "time.h"
#include "cmd_db.h"
#include "rpmh.h"

#define wait_ms(ms)             darwin_wait_ms((ms), leaving)

static inline void
wait_us(uint32_t us)
{
	if (leaving || !ml_get_interrupts_enabled()) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

/* ---- boot arguments --------------------------------------------------------------------------------- */

/* boot-arg earpiece=0|1: enable the WCD9375 top earpiece for stereo playback on miatoll (default 1) */
static uint32_t ear_enable = 1;
/* boot-arg earpiece_gain=0..16: WCD9375 EAR PA analog gain index (0=+6 dB default, 2=+3 dB, 4=0 dB, 16=-18 dB) */
static uint32_t ear_pa_gain = 0;
/* boot-arg earpiece_boost=N: digital gain boost for the earpiece in eighths of a dB (default 72 = +9.0 dB, max 192) */
static uint32_t ear_boost = 72;
/* boot-arg earpiece_trim=N: extra digital attenuation for the earpiece in eighths of a dB (default 0) */
static uint32_t ear_trim = 0;

#define EAR_BOOST_MAX           192u            /* +24.0 dB */
#define EAR_VOL_DB_MAX          18              /* Bolero RX0_VOL_CTL ceiling (guarded upstream by board/guard.c) */

static bool args_parsed;

static void
parse_args(void)
{
	if (args_parsed) {
		return;
	}
	args_parsed = true;
	PE_parse_boot_argn("earpiece", &ear_enable, sizeof(ear_enable));
	if (PE_parse_boot_argn("earpiece_gain", &ear_pa_gain, sizeof(ear_pa_gain)) && ear_pa_gain > 16) {
		ear_pa_gain = 16;
	}
	if (PE_parse_boot_argn("earpiece_boost", &ear_boost, sizeof(ear_boost)) && ear_boost > EAR_BOOST_MAX) {
		ear_boost = EAR_BOOST_MAX;
	}
	if (PE_parse_boot_argn("earpiece_trim", &ear_trim, sizeof(ear_trim)) && ear_trim > DARWIN_AUDIO_BELOW_MOST) {
		ear_trim = DARWIN_AUDIO_BELOW_MOST;
	}
}

bool
miatoll_earpiece_enabled(void)
{
	if (!darwin_is_miatoll()) {
		return false;
	}
	parse_args();
	return ear_enable != 0;
}

/* ---- MMIO blocks (SM7125 / miatoll) ----------------------------------------------------------------- */

#define TLMM_WEST_PHYS          0x03500000u
#define TLMM_WEST_SIZE          0x80000u
#define PIN_CODEC_RESET         58u             /* west tile: qcom,wcd-rst-gpio-node */
#define TLMM_CFG(n)             (0x1000u * (n))
#define TLMM_IO(n)              (0x1000u * (n) + 4u)

#define VA_MACRO_PHYS           0x62770000u
#define TX_MACRO_PHYS           0x62620000u
#define RX_MACRO_PHYS           0x62600000u
#define TX_SWR_PHYS             0x62630000u     /* swr2: codec control bus (wcd937x-tx-slave) */
#define RX_SWR_PHYS             0x62610000u     /* swr1: RX audio datapath (wcd937x-rx-slave) */
#define LPI_PHYS                0x627c0000u
#define LPI_SLEW_PHYS           0x6295a000u

struct ear_block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static struct ear_block tlmm_west = { "TLMM west", TLMM_WEST_PHYS, TLMM_WEST_SIZE, 0 };
static struct ear_block va_macro  = { "VA_MACRO", VA_MACRO_PHYS, 0x1000u, 0 };
static struct ear_block tx_macro  = { "TX_MACRO", TX_MACRO_PHYS, 0x1000u, 0 };
static struct ear_block rx_macro  = { "RX_MACRO", RX_MACRO_PHYS, 0x1000u, 0 };
static struct ear_block lpi       = { "LPI TLMM", LPI_PHYS, 0x10000u, 0 };
static struct ear_block lpi_slew  = { "LPI slew", LPI_SLEW_PHYS, 0x1000u, 0 };

static bool prepared, started, broken;

static bool
blk_map(struct ear_block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	return b->base != 0;
}

static uint32_t
blk_rd(struct ear_block *b, uint32_t off)
{
	if (!blk_map(b)) {
		return 0;
	}
	return rd(b->base + off);
}

static bool
blk_put(struct ear_block *b, const char *what, uint32_t off, uint32_t val, uint32_t check)
{
	uint32_t back;

	if (broken || !blk_map(b)) {
		return false;
	}
	wr(b->base + off, val);
	if (check == 0) {
		return true;
	}
	back = rd(b->base + off);
	if ((back & check) != (val & check)) {
		say("earpiece: %s %s (%#x) <- %#x, reads %#x\n", b->name, what, b->phys + off, val, back);
		return false;
	}
	return true;
}

static bool
blk_bits(struct ear_block *b, const char *what, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t cur;

	if (broken || !blk_map(b)) {
		return false;
	}
	cur = rd(b->base + off);
	return blk_put(b, what, off, (cur & ~mask) | (val & mask), mask);
}

/* ---- PMIC supplies via RPMh (ldoa10, ldoa15) -------------------------------------------------------- */

#define VRM_VOLTAGE             0x0u
#define VRM_ENABLE              0x4u
#define VRM_MODE                0x8u
#define VRM_MODE_LDO_HPM        7u

static vm_offset_t rpmh_rsc, rpmh_cmd_db;
static uint32_t ldoa10_addr, ldoa15_addr;

static uint32_t
rpmh_lookup(const char *name)
{
	const struct darwin_board *b = darwin_board();
	const struct cmd_db_header *db;

	if (b == NULL || b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0) {
		return 0;
	}
	if (rpmh_cmd_db == 0) {
		rpmh_cmd_db = ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	}
	if (rpmh_rsc == 0) {
		rpmh_rsc = ml_io_map(b->rpmh.rsc, 0x10000u);
	}
	db = (const struct cmd_db_header *)rpmh_cmd_db;
	if (db == NULL || rpmh_rsc == 0 || !darwin_cmd_db_valid(db)) {
		return 0;
	}
	return darwin_cmd_db_address(db, b->rpmh.cmd_db_size, name);
}

static bool
supply_vote(const char *name, uint32_t mv, uint32_t *saved_addr)
{
	const struct darwin_board *b = darwin_board();
	uint32_t base = rpmh_lookup(name);
	uint32_t addr[3], data[3];
	const char *err;

	if (base == 0 || ((base >> 16) & 0x7u) != 4u) {
		say("earpiece: RPMh has no VRM regulator %s (addr %#x)\n", name, base);
		return false;
	}
	addr[0] = base + VRM_VOLTAGE;
	addr[1] = base + VRM_MODE;
	addr[2] = base + VRM_ENABLE;
	data[0] = mv;
	data[1] = VRM_MODE_LDO_HPM;
	data[2] = 1u;
	*saved_addr = base;
	err = darwin_rpmh_send_shared(rpmh_rsc, b->rpmh.tcs_offset, addr, data, 3, leaving);
	if (err != NULL) {
		say("earpiece: RPMh %s (%u mV) failed: %s\n", name, mv, err);
		return false;
	}
	return true;
}

static void
supply_unvote(const char *name, uint32_t *saved_addr)
{
	const struct darwin_board *b = darwin_board();
	uint32_t addr, data = 0;

	if (*saved_addr == 0 || rpmh_rsc == 0 || b == NULL) {
		return;
	}
	addr = *saved_addr + VRM_ENABLE;
	(void)darwin_rpmh_send_shared(rpmh_rsc, b->rpmh.tcs_offset, &addr, &data, 1, leaving);
	say("earpiece: RPMh %s vote withdrawn\n", name);
	*saved_addr = 0;
}

static bool
supplies_on(void)
{
	if (!supply_vote("ldoa10", 1800, &ldoa10_addr) || !supply_vote("ldoa15", 1800, &ldoa15_addr)) {
		return false;
	}
	/* wcd937x_codec_enable_vdd_buck(): >= 200 us after LDO15 (cdc-vdd-buck) enable */
	wait_us(300);
	say("earpiece: supplies ldoa10 and ldoa15 enabled at 1800 mV\n");
	return true;
}

static void
supplies_off(void)
{
	supply_unvote("ldoa15", &ldoa15_addr);
	supply_unvote("ldoa10", &ldoa10_addr);
}

/* ---- AFE votes and Bolero reference clocks (0x30c, 0x30d) ------------------------------------------- */

#define APR_SVC_AFE                                     4
#define APR_BASIC_RSP_RESULT                            0x000110e8u
#define APR_WAIT_MS                                     1000u
#define AFE_SVC_CMD_SET_PARAM                           0x000100f3u
#define AFE_MODULE_CLOCK_SET                            0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                          0x00010290u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST       0x000100f4u
#define AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST   0x000100f5u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST     0x000100f6u
#define LPASS_HW_MACRO_BLOCK                            3u
#define LPASS_HW_DCODEC_BLOCK                           4u
#define CLOCK_TX_CORE                                   0x30cu
#define CLOCK_TX_NPL                                    0x30du
#define CLOCK_HZ                                        19200000u
#define CLOCK_COUPLE_NO                                 1u

struct ear_afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct ear_afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

static uint32_t vote_handle[5];
static bool voted[5], tx_core_on, tx_npl_on;

static bool
afe_cmd(const char *what, uint32_t opcode, const void *payload, uint32_t len, uint32_t wanted,
    struct darwin_apr_answer *ans)
{
	struct darwin_apr_answer local;

	if (ans == NULL) {
		ans = &local;
	}
	if (!darwin_adsp_apr(APR_SVC_AFE, 0, 0, opcode, payload, len, APR_WAIT_MS, ans)) {
		say("earpiece: AFE %s: NO ANSWER\n", what);
		return false;
	}
	if (ans->opcode == APR_BASIC_RSP_RESULT && ans->words[0] == opcode) {
		if (ans->words[1] != 0) {
			say("earpiece: AFE %s: REFUSED (%s)\n", what, darwin_apr_status_name(ans->words[1]));
			return false;
		}
		return wanted == 0;
	}
	if (wanted != 0 && ans->opcode == wanted) {
		return true;
	}
	say("earpiece: AFE %s: unexpected opcode %#x\n", what, ans->opcode);
	return false;
}

static bool
afe_clock(const char *what, uint32_t id, bool on)
{
	uint8_t pkt[16 + sizeof(struct ear_afe_param) + sizeof(struct ear_afe_clock_set)];
	uint32_t *hdr = (uint32_t *)pkt;
	struct ear_afe_param *p = (struct ear_afe_param *)(pkt + 16);
	struct ear_afe_clock_set clk = { 1, id, CLOCK_HZ, CLOCK_COUPLE_NO, 0, on ? 1u : 0u };

	bzero(pkt, sizeof(pkt));
	hdr[0] = (uint32_t)(sizeof(*p) + sizeof(clk));
	p->module = AFE_MODULE_CLOCK_SET;
	p->param = AFE_PARAM_ID_CLOCK_SET;
	p->size = (uint16_t)sizeof(clk);
	memcpy(pkt + 16 + sizeof(*p), &clk, sizeof(clk));
	return afe_cmd(what, AFE_SVC_CMD_SET_PARAM, pkt, sizeof(pkt), 0, NULL);
}

static bool
lpass_vote(uint32_t block, const char *client)
{
	struct {
		uint32_t block;
		char client[8];
	} __attribute__((packed)) req = { block, { 0 } };
	struct darwin_apr_answer ans;

	strlcpy(req.client, client, sizeof(req.client));
	if (!afe_cmd(client, AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &req, sizeof(req),
	    AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &ans)) {
		return false;
	}
	vote_handle[block] = ans.words[0];
	voted[block] = true;
	return true;
}

static void
lpass_devote(uint32_t block)
{
	uint32_t req[2] = { block, vote_handle[block] };

	if (!voted[block]) {
		return;
	}
	(void)afe_cmd("devote", AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST, req, sizeof(req), 0, NULL);
	voted[block] = false;
}

static bool
afe_clocks_on(void)
{
	if (!lpass_vote(LPASS_HW_MACRO_BLOCK, "LPASS_HW_MACRO") ||
	    !lpass_vote(LPASS_HW_DCODEC_BLOCK, "LPASS_HW_DCODEC")) {
		return false;
	}
	tx_core_on = true;
	if (!afe_clock("TX_CORE_CLK (0x30c) 19.2 MHz on", CLOCK_TX_CORE, true)) {
		return false;
	}
	tx_npl_on = true;
	return afe_clock("TX_NPL_CLK (0x30d) 19.2 MHz on", CLOCK_TX_NPL, true);
}

static void
afe_clocks_off(void)
{
	if (tx_npl_on) {
		(void)afe_clock("TX_NPL_CLK off", CLOCK_TX_NPL, false);
		tx_npl_on = false;
	}
	if (tx_core_on) {
		(void)afe_clock("TX_CORE_CLK off", CLOCK_TX_CORE, false);
		tx_core_on = false;
	}
	lpass_devote(LPASS_HW_DCODEC_BLOCK);
	lpass_devote(LPASS_HW_MACRO_BLOCK);
}

/* ---- codec reset pin (TLMM west GPIO 58) & LPI SoundWire pins --------------------------------------- */

static uint32_t saved_rst_cfg, saved_rst_io;
static bool rst_taken;

static void
reset_pin_low_now(void)
{
	if (tlmm_west.base != 0) {
		wr(tlmm_west.base + TLMM_IO(PIN_CODEC_RESET), 0);
		wr(tlmm_west.base + TLMM_CFG(PIN_CODEC_RESET), 0x3c0u);  /* gpio, 16 mA, no pull, output */
	}
}

static bool
reset_release(void)
{
	if (!blk_map(&tlmm_west)) {
		return false;
	}
	saved_rst_cfg = rd(tlmm_west.base + TLMM_CFG(PIN_CODEC_RESET));
	saved_rst_io = rd(tlmm_west.base + TLMM_IO(PIN_CODEC_RESET));
	rst_taken = true;
	if (!blk_put(&tlmm_west, "gpio58 reset low", TLMM_IO(PIN_CODEC_RESET), 0, 2) ||
	    !blk_put(&tlmm_west, "gpio58 cfg 16mA out", TLMM_CFG(PIN_CODEC_RESET), 0x3c0u, 0x3ffu)) {
		return false;
	}
	wait_us(50);
	if (!blk_put(&tlmm_west, "gpio58 reset high", TLMM_IO(PIN_CODEC_RESET), 2, 2)) {
		return false;
	}
	wait_us(100);
	return true;
}

static void
reset_restore(void)
{
	if (!rst_taken || tlmm_west.base == 0) {
		return;
	}
	wr(tlmm_west.base + TLMM_IO(PIN_CODEC_RESET), 0);
	wr(tlmm_west.base + TLMM_CFG(PIN_CODEC_RESET), saved_rst_cfg);
	wr(tlmm_west.base + TLMM_IO(PIN_CODEC_RESET), saved_rst_io & 2u);
	rst_taken = false;
}

/* LPI pins for TX SWR (0, 1, 2, 14) and RX SWR (3, 4, 5): live.dts qcom,lpi-slew-offset-tbl */
static const struct {
	uint8_t pin;
	uint8_t pull;           /* 0 no pull (clk), 2 keeper (data) */
	int8_t slew_bit;        /* bit offset in LPI_SLEW; -1 = do not touch (gpio14 shares tbl[14]=0) */
} lpi_swr_pins[] = {
	{ 0,  0,  0 },          /* tx_swr_clk */
	{ 1,  2,  2 },          /* tx_swr_data0 */
	{ 2,  2,  4 },          /* tx_swr_data1 */
	{ 14, 2, -1 },          /* tx_swr_data2 */
	{ 3,  0,  8 },          /* rx_swr_clk */
	{ 4,  2, 10 },          /* rx_swr_data0 */
	{ 5,  2, 12 },          /* rx_swr_data1 */
};
#define LPI_SWR_PIN_COUNT       (sizeof(lpi_swr_pins) / sizeof(lpi_swr_pins[0]))

static uint32_t saved_lpi_cfg[LPI_SWR_PIN_COUNT], saved_lpi_dir[LPI_SWR_PIN_COUNT];
static uint32_t saved_lpi_slew, lpi_slew_mask;
static bool lpi_taken;

static bool
lpi_pins_on(void)
{
	uint32_t slew;

	if (!blk_map(&lpi) || !blk_map(&lpi_slew)) {
		return false;
	}
	for (size_t i = 0; i < LPI_SWR_PIN_COUNT; i++) {
		uint32_t off = 0x1000u * lpi_swr_pins[i].pin;

		saved_lpi_cfg[i] = rd(lpi.base + off);
		saved_lpi_dir[i] = rd(lpi.base + off + 4u);
	}
	saved_lpi_slew = rd(lpi_slew.base);
	lpi_slew_mask = 0;
	lpi_taken = true;
	slew = saved_lpi_slew;
	for (size_t i = 0; i < LPI_SWR_PIN_COUNT; i++) {
		if (lpi_swr_pins[i].slew_bit >= 0) {
			uint32_t shift = (uint32_t)lpi_swr_pins[i].slew_bit;

			slew = (slew & ~(3u << shift)) | (3u << shift);
			lpi_slew_mask |= 3u << shift;
		}
	}
	if (!blk_put(&lpi_slew, "slew 3", 0, slew, lpi_slew_mask)) {
		return false;
	}
	for (size_t i = 0; i < LPI_SWR_PIN_COUNT; i++) {
		uint32_t off = 0x1000u * lpi_swr_pins[i].pin;
		/* func1 (1 << 2), 10 mA ((10/2 - 1) << 6 = 4 << 6), pull, input (oe=0) */
		uint32_t cfg = (saved_lpi_cfg[i] & ~0x3ffu) | lpi_swr_pins[i].pull | (1u << 2) | (4u << 6);

		if (!blk_put(&lpi, "swr pin cfg", off, cfg, 0x3ffu) ||
		    !blk_put(&lpi, "swr pin dir", off + 4u, 0, 2u)) {
			return false;
		}
	}
	return true;
}

static void
lpi_pins_restore(void)
{
	if (!lpi_taken || lpi.base == 0 || lpi_slew.base == 0) {
		return;
	}
	for (size_t i = 0; i < LPI_SWR_PIN_COUNT; i++) {
		uint32_t off = 0x1000u * lpi_swr_pins[i].pin;

		wr(lpi.base + off, saved_lpi_cfg[i]);
		wr(lpi.base + off + 4u, saved_lpi_dir[i]);
	}
	wr(lpi_slew.base, (rd(lpi_slew.base) & ~lpi_slew_mask) | (saved_lpi_slew & lpi_slew_mask));
	lpi_taken = false;
}

/* ---- Bolero VA / TX / RX macro clocks & RX0 path ---------------------------------------------------- */

#define VA_MCLK_CONTROL         0x000u
#define VA_FS_CNT_CONTROL       0x004u
#define VA_TOP_CFG0             0x080u

#define TX_MCLK_CONTROL         0x000u
#define TX_FS_CNT_CONTROL       0x004u
#define TX_SWR_CONTROL          0x008u
#define TX_FREQ_MCLK            0x090u

/* RX_MACRO offsets (BOLERO_CDC_RX_* minus RX_START_OFFSET = 0x1000) */
#define RX_MCLK_CONTROL         0x100u
#define RX_FS_CNT_CONTROL       0x104u
#define RX_SWR_CONTROL          0x108u
#define RX_INP_MUX_INT0_CFG0    0x180u
#define RX_CLSH_CRC             0x200u
#define RX_CLSH_DECAY_CTRL      0x208u
#define RX_CLSH_HPH_V_PA        0x20cu
#define RX_CLSH_K1_MSB          0x21cu
#define RX_CLSH_K1_LSB          0x220u
#define RX_RX0_PATH_CTL         0x400u
#define RX_RX0_PATH_CFG0        0x404u
#define RX_RX0_PATH_CFG1        0x408u
#define RX_RX0_PATH_CFG2        0x40cu
#define RX_RX0_PATH_CFG3        0x410u
#define RX_RX0_VOL_CTL          0x414u
#define RX_RX0_PATH_SEC7        0x434u
#define RX_RX0_PATH_DSM_CTL     0x440u

static bool macro_clocks_taken, rx0_path_taken;
static int vol_db_now = -84;

static bool
macro_clocks_on(void)
{
	macro_clocks_taken = true;
	/* VA_MACRO fs-gen sequence (bolero_clk_rsc_fs_gen_request) */
	if (!blk_bits(&va_macro, "MCLK_CONTROL", VA_MCLK_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&va_macro, "FS_CNT_CONTROL set", VA_FS_CNT_CONTROL, 0x03u, 0x03u) ||
	    !blk_bits(&va_macro, "FS_CNT_CONTROL clr rst", VA_FS_CNT_CONTROL, 0x03u, 0x01u) ||
	    !blk_bits(&va_macro, "TOP_CFG0", VA_TOP_CFG0, 0x02u, 0x02u)) {
		return false;
	}
	/* TX_MACRO clocks + swr2 clock/reset (tx_macro_mclk_enable + tx_macro_tx_va_mclk_enable) */
	if (!blk_put(&tx_macro, "FREQ_MCLK 9.6MHz", TX_FREQ_MCLK, 1u, 0) ||
	    !blk_bits(&tx_macro, "MCLK_CONTROL", TX_MCLK_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&tx_macro, "FS_CNT_CONTROL", TX_FS_CNT_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&tx_macro, "SWR_CONTROL rst", TX_SWR_CONTROL, 0x02u, 0x02u) ||
	    !blk_bits(&tx_macro, "SWR_CONTROL on", TX_SWR_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&tx_macro, "SWR_CONTROL rel", TX_SWR_CONTROL, 0x02u, 0x00u)) {
		return false;
	}
	/* RX_MACRO clocks + swr1 clock/reset (rx_macro_mclk_enable + rx_macro_swr_clk_enable) */
	if (!blk_bits(&rx_macro, "MCLK_CONTROL bit0", RX_MCLK_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "MCLK_CONTROL bit1", RX_MCLK_CONTROL, 0x02u, 0x02u) ||
	    !blk_bits(&rx_macro, "FS_CNT_CONTROL clr rst", RX_FS_CNT_CONTROL, 0x02u, 0x00u) ||
	    !blk_bits(&rx_macro, "FS_CNT_CONTROL on", RX_FS_CNT_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "SWR_CONTROL rst", RX_SWR_CONTROL, 0x02u, 0x02u) ||
	    !blk_bits(&rx_macro, "SWR_CONTROL on", RX_SWR_CONTROL, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "SWR_CONTROL rel", RX_SWR_CONTROL, 0x02u, 0x00u)) {
		return false;
	}
	/* rx_macro_reg_init[] defaults for RX0 */
	return blk_bits(&rx_macro, "RX0_PATH_SEC7", RX_RX0_PATH_SEC7, 0x07u, 0x02u) &&
	       blk_bits(&rx_macro, "RX0_PATH_CFG3", RX_RX0_PATH_CFG3, 0x03u, 0x02u);
}

static void
macro_clocks_off(void)
{
	if (!macro_clocks_taken) {
		return;
	}
	if (rx_macro.base != 0) {
		wr(rx_macro.base + RX_SWR_CONTROL, rd(rx_macro.base + RX_SWR_CONTROL) & ~0x01u);
		wr(rx_macro.base + RX_FS_CNT_CONTROL, (rd(rx_macro.base + RX_FS_CNT_CONTROL) & ~0x01u) | 0x02u);
		wr(rx_macro.base + RX_MCLK_CONTROL, rd(rx_macro.base + RX_MCLK_CONTROL) & ~0x03u);
	}
	if (tx_macro.base != 0) {
		wr(tx_macro.base + TX_SWR_CONTROL, rd(tx_macro.base + TX_SWR_CONTROL) & ~0x01u);
		wr(tx_macro.base + TX_FS_CNT_CONTROL, rd(tx_macro.base + TX_FS_CNT_CONTROL) & ~0x01u);
		wr(tx_macro.base + TX_MCLK_CONTROL, rd(tx_macro.base + TX_MCLK_CONTROL) & ~0x01u);
		wr(tx_macro.base + TX_FREQ_MCLK, 0);
	}
	if (va_macro.base != 0) {
		wr(va_macro.base + VA_TOP_CFG0, rd(va_macro.base + VA_TOP_CFG0) & ~0x02u);
		wr(va_macro.base + VA_FS_CNT_CONTROL, rd(va_macro.base + VA_FS_CNT_CONTROL) & ~0x03u);
		wr(va_macro.base + VA_MCLK_CONTROL, rd(va_macro.base + VA_MCLK_CONTROL) & ~0x01u);
	}
	macro_clocks_taken = false;
}

static bool
rx0_path_on(void)
{
	rx0_path_taken = true;
	/* INT0_1 MIX1 INP0 = RX0 (5 = Left channel from RX_CDC_DMA_RX_0), DEM = CLSH_DSM_OUT, EAR mode ON */
	if (!blk_bits(&rx_macro, "INP_MUX_INT0_CFG0 = RX0", RX_INP_MUX_INT0_CFG0, 0x0fu, 5u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CFG0 look-ahead", RX_RX0_PATH_CFG0, 0x08u, 0x08u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CFG1 CLSH_DSM", RX_RX0_PATH_CFG1, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CTL 48kHz", RX_RX0_PATH_CTL, 0x0fu, 0x04u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CTL mute", RX_RX0_PATH_CTL, 0x10u, 0x10u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_DSM_CTL on", RX_RX0_PATH_DSM_CTL, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CFG2", RX_RX0_PATH_CFG2, 0x03u, 0x03u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CFG1 EAR mode", RX_RX0_PATH_CFG1, 0x02u, 0x02u) ||
	    /* Class-H controller in Bolero RX_MACRO (rx_macro_config_classh, ear mode = 0x39) */
	    !blk_bits(&rx_macro, "CLSH_CRC on", RX_CLSH_CRC, 0x01u, 0x01u) ||
	    !blk_bits(&rx_macro, "CLSH_K1_LSB", RX_CLSH_K1_LSB, 0xffu, 0xc0u) ||
	    !blk_bits(&rx_macro, "CLSH_K1_MSB", RX_CLSH_K1_MSB, 0x0fu, 0x00u) ||
	    !blk_bits(&rx_macro, "CLSH_HPH_V_PA ear", RX_CLSH_HPH_V_PA, 0x3fu, 0x39u) ||
	    !blk_bits(&rx_macro, "CLSH_DECAY_CTRL", RX_CLSH_DECAY_CTRL, 0x07u, 0x00u) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CFG0 CLSH", RX_RX0_PATH_CFG0, 0x40u, 0x40u) ||
	    !blk_put(&rx_macro, "RX0_VOL_CTL -84dB", RX_RX0_VOL_CTL, (uint8_t)(int8_t)-84, 0xffu) ||
	    !blk_bits(&rx_macro, "RX0_PATH_CTL clk on", RX_RX0_PATH_CTL, 0x20u, 0x20u)) {
		return false;
	}
	vol_db_now = -84;
	return true;
}

static void
rx0_path_off(void)
{
	if (!rx0_path_taken || rx_macro.base == 0) {
		return;
	}
	wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) | 0x10u);
	wr(rx_macro.base + RX_RX0_PATH_DSM_CTL, rd(rx_macro.base + RX_RX0_PATH_DSM_CTL) & ~0x01u);
	wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) & ~0x20u);
	wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) | 0x40u);
	wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) & ~0x40u);
	wr(rx_macro.base + RX_RX0_PATH_CFG2, rd(rx_macro.base + RX_RX0_PATH_CFG2) & ~0x03u);
	wr(rx_macro.base + RX_CLSH_CRC, rd(rx_macro.base + RX_CLSH_CRC) & ~0x01u);
	wr(rx_macro.base + RX_RX0_PATH_CFG1, rd(rx_macro.base + RX_RX0_PATH_CFG1) & ~0x03u);
	wr(rx_macro.base + RX_RX0_PATH_CFG0, rd(rx_macro.base + RX_RX0_PATH_CFG0) & ~0x48u);
	wr(rx_macro.base + RX_INP_MUX_INT0_CFG0, rd(rx_macro.base + RX_INP_MUX_INT0_CFG0) & ~0x0fu);
	rx0_path_taken = false;
}

/* ---- SoundWire masters (swr2 TX control + swr1 RX datapath) ----------------------------------------- */

#define SWRM_COMP_HW_VERSION                0x0000u
#define SWRM_COMP_CFG                       0x0004u
#define SWRM_COMP_SW_RESET                  0x0008u
#define SWRM_COMP_STATUS                    0x0014u
#define SWRM_INTERRUPT_EN                   0x0204u
#define SWRM_INTERRUPT_CLEAR                0x0208u
#define SWRM_CPU1_INTERRUPT_EN              0x0210u
#define SWRM_CMD_FIFO_WR_CMD                0x0300u
#define SWRM_CMD_FIFO_RD_CMD                0x0304u
#define SWRM_CMD_FIFO_CMD                   0x0308u
#define SWRM_CMD_FIFO_STATUS                0x030cu
#define SWRM_CMD_FIFO_CFG                   0x0314u
#define SWRM_CMD_FIFO_RD_FIFO               0x0318u
#define SWRM_ENUMERATOR_CFG                 0x0500u
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_1(m)   (0x0530u + 0x8u * (m))
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_2(m)   (0x0534u + 0x8u * (m))
#define SWRM_MCP_FRAME_CTRL_BANK(b)         (0x101cu + 0x40u * (b))
#define SWRM_MCP_BUS_CTRL                   0x1044u
#define SWRM_MCP_CFG                        0x1048u
#define SWRM_MCP_STATUS                     0x104cu
#define SWRM_MCP_SLV_STATUS                 0x1090u
#define SWRM_DP_PORT_CTRL_BANK(n, b)        (0x1124u + 0x100u * ((n) - 1u) + 0x40u * (b))
#define SWRM_DP_PORT_CTRL_2_BANK(n, b)      (0x1128u + 0x100u * ((n) - 1u) + 0x40u * (b))
#define SWRM_DP_BLOCK_CTRL_1(n)             (0x112cu + 0x100u * ((n) - 1u))
#define SWRM_DP_PORT_HCTRL_BANK(n, b)       (0x1134u + 0x100u * ((n) - 1u) + 0x40u * (b))
#define SWRM_DP_BLOCK_CTRL3_BANK(n, b)      (0x1138u + 0x100u * ((n) - 1u) + 0x40u * (b))

#define SWRM_VERSION_1_5_1                  0x01050001u
#define SWRM_INTERRUPT_STATUS_MASK          0x1fdfdu
#define SWR_BUS_HZ                          9600000u
#define SWR_FRAME_SYNC_HZ                   4000u

#define SWRS_SCP_FRAME_CTRL_BANK(b)         (0x0060u + 0x10u * (b))
#define SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(b)  (0x00e0u + 0x10u * (b))
#define SWRS_DP_BLOCK_CONTROL_1(p)          (0x0103u + 0x100u * (p))
#define SWRS_DP_CHANNEL_ENABLE_BANK(p, b)   (0x0120u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_SAMPLE_CONTROL_1_BANK(p, b) (0x0122u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_OFFSET_CONTROL_1_BANK(p, b) (0x0124u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_OFFSET_CONTROL_2_BANK(p, b) (0x0125u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_HCONTROL_BANK(p, b)         (0x0126u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_BLOCK_CONTROL_3_BANK(p, b)  (0x0127u + 0x100u * (p) + 0x10u * (b))
#define SWRS_DP_LANE_CONTROL_BANK(p, b)     (0x0128u + 0x100u * (p) + 0x10u * (b))

#define WCD937X_TX_SLAVE_ID                 0x000a01170223ull
#define WCD937X_RX_SLAVE_ID                 0x000a01170224ull

struct swr_ctrl {
	struct ear_block blk;
	uint32_t hw_version;
	uint8_t read_id, write_id;
	uint8_t dev_num;
	bool active;
};

static struct swr_ctrl tx_swr = { .blk = { "swr2 (TX)", TX_SWR_PHYS, 0x2000u, 0 } };
static struct swr_ctrl rx_swr = { .blk = { "swr1 (RX)", RX_SWR_PHYS, 0x2000u, 0 } };

static bool
swr_master_on(struct swr_ctrl *m)
{
	uint32_t ssp = (SWR_BUS_HZ * 2u) / (50u * 2u * SWR_FRAME_SYNC_HZ);
	uint32_t cfg;

	if (!blk_map(&m->blk)) {
		return false;
	}
	m->hw_version = blk_rd(&m->blk, SWRM_COMP_HW_VERSION);
	m->read_id = 0;
	m->write_id = 0;
	m->dev_num = 0;
	m->active = true;
	/* swrm_runtime_resume() + swrm_master_init() */
	if (!blk_put(&m->blk, "COMP_SW_RESET 1", SWRM_COMP_SW_RESET, 1u, 0) ||
	    !blk_put(&m->blk, "COMP_SW_RESET 2", SWRM_COMP_SW_RESET, 1u, 0) ||
	    !blk_put(&m->blk, "MCP_BUS_CTRL rst", SWRM_MCP_BUS_CTRL, 1u, 0)) {
		return false;
	}
	cfg = (blk_rd(&m->blk, SWRM_MCP_CFG) & ~0x3e0000u) | (0x1fu << 17);
	if (!blk_put(&m->blk, "MCP_FRAME_CTRL 50x2", SWRM_MCP_FRAME_CTRL_BANK(0),
	    (1u << 3) | 0u | ((ssp - 1u) << 16), 0xffffffffu) ||
	    !blk_put(&m->blk, "ENUMERATOR_CFG auto", SWRM_ENUMERATOR_CFG, 1u, 1u) ||
	    !blk_put(&m->blk, "MCP_CFG 31 pings", SWRM_MCP_CFG, cfg, 0x3e0000u) ||
	    !blk_put(&m->blk, "CMD_FIFO_CFG 3 retries", SWRM_CMD_FIFO_CFG, 3u, 0x7u) ||
	    !blk_put(&m->blk, "MCP_BUS_CTRL clk", SWRM_MCP_BUS_CTRL, 2u, 0) ||
	    !blk_put(&m->blk, "COMP_CFG pulse", SWRM_COMP_CFG, 2u, 0) ||
	    !blk_put(&m->blk, "COMP_CFG enable", SWRM_COMP_CFG, 3u, 0) ||
	    !blk_put(&m->blk, "INTERRUPT_CLEAR", SWRM_INTERRUPT_CLEAR, 0xffffffffu, 0) ||
	    !blk_put(&m->blk, "INTERRUPT_EN", SWRM_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) ||
	    !blk_put(&m->blk, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0)) {
		return false;
	}
	/* swrm_check_link_status(): only poll COMP_STATUS for version > 1.5.1 */
	if (m->hw_version > SWRM_VERSION_1_5_1) {
		bool linked = false;

		for (int i = 0; i < 100 && !linked; i++) {
			linked = (blk_rd(&m->blk, SWRM_COMP_STATUS) & 1u) != 0;
			if (!linked) {
				wait_us(510);
			}
		}
		if (!linked) {
			say("earpiece: %s link did not come up (ver %#x, status %#x)\n", m->blk.name, m->hw_version,
			    blk_rd(&m->blk, SWRM_COMP_STATUS));
			return false;
		}
	} else {
		wait_ms(1);
	}
	if (m->hw_version >= SWRM_VERSION_1_5_1) {
		(void)blk_put(&m->blk, "CMD_FIFO_CFG cont", SWRM_CMD_FIFO_CFG,
		    blk_rd(&m->blk, SWRM_CMD_FIFO_CFG) | 0x80000000u, 0);
	}
	say("earpiece: %s up (HW ver %#x, COMP_STATUS %#x)\n", m->blk.name, m->hw_version,
	    blk_rd(&m->blk, SWRM_COMP_STATUS));
	return true;
}

static void
swr_master_off(struct swr_ctrl *m)
{
	if (!m->active || m->blk.base == 0) {
		return;
	}
	wr(m->blk.base + SWRM_COMP_CFG, 0);
	wr(m->blk.base + SWRM_INTERRUPT_EN, 0);
	wr(m->blk.base + SWRM_CPU1_INTERRUPT_EN, 0);
	wr(m->blk.base + SWRM_COMP_SW_RESET, 1u);
	m->active = false;
	m->dev_num = 0;
}

static bool
swr_wait_slave(struct swr_ctrl *m, uint64_t want_id)
{
	for (int ms = 0; ms < 250; ms++) {
		uint32_t slv_status = blk_rd(&m->blk, SWRM_MCP_SLV_STATUS);

		for (uint8_t d = 1; d <= 11; d++) {
			uint64_t id = ((uint64_t)blk_rd(&m->blk, SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d)) << 32) |
			    blk_rd(&m->blk, SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));
			uint32_t st = (slv_status >> (2u * d)) & 3u;

			if ((id & 0xffffffffffffull) == want_id && (st == 1u || st == 2u)) {
				m->dev_num = d;
				say("earpiece: %s enumerated slave %#llx as dev %u (status %u) in %d ms\n",
				    m->blk.name, want_id, d, st, ms);
				return true;
			}
		}
		wait_ms(1);
	}
	say("earpiece: %s slave %#llx did not enumerate (SLV_STATUS %#x)\n", m->blk.name, want_id,
	    blk_rd(&m->blk, SWRM_MCP_SLV_STATUS));
	return false;
}

static void
swr_wr_raw(struct swr_ctrl *m, uint8_t dev, uint16_t reg, uint8_t val, uint8_t id)
{
	uint32_t cmd = (uint32_t)reg | ((uint32_t)id << 16) | ((uint32_t)dev << 20) | ((uint32_t)val << 24);

	for (int i = 0; i < 20 && (((blk_rd(&m->blk, SWRM_CMD_FIFO_STATUS) >> 8) & 0x1fu) >= 16u); i++) {
		wait_us(500);
	}
	wr(m->blk.base + SWRM_CMD_FIFO_WR_CMD, cmd);
	wait_us(155);
}

static void
swr_wr(struct swr_ctrl *m, uint8_t dev, uint16_t reg, uint8_t val)
{
	m->write_id = m->write_id < 14 ? (uint8_t)(m->write_id + 1) : 0;
	swr_wr_raw(m, dev, reg, val, m->write_id);
}

static void
swr_broadcast(struct swr_ctrl *m, uint16_t reg, uint8_t val)
{
	swr_wr_raw(m, 0xfu, reg, val, 0xfu);
	wait_ms(10);
}

static bool
swr_rd(struct swr_ctrl *m, uint8_t dev, uint16_t reg, uint8_t *val)
{
	uint32_t cmd, ans = 0;

	m->read_id = m->read_id < 14 ? (uint8_t)(m->read_id + 1) : 0;
	cmd = (uint32_t)reg | ((uint32_t)m->read_id << 16) | ((uint32_t)dev << 20) | (1u << 24);
	wait_us(105);
	wr(m->blk.base + SWRM_CMD_FIFO_RD_CMD, cmd);
	wait_us(255);
	for (int tries = 0; tries < 5; tries++) {
		ans = blk_rd(&m->blk, SWRM_CMD_FIFO_RD_FIFO);
		if (((ans >> 8) & 0xfu) == m->read_id) {
			*val = (uint8_t)(ans & 0xffu);
			return true;
		}
		wait_us(505);
		if (tries == 3) {
			wr(m->blk.base + SWRM_CMD_FIFO_CMD, 1u);
			wr(m->blk.base + SWRM_CMD_FIFO_RD_CMD, cmd);
			wait_us(255);
		}
	}
	say("earpiece: %s read dev %u reg %#x failed (fifo %#x, got %#x, want id %u)\n",
	    m->blk.name, dev, reg, blk_rd(&m->blk, SWRM_CMD_FIFO_STATUS), ans, m->read_id);
	return false;
}

/* ---- WCD9375 codec registers (all accessed over swr2 / tx_swr) -------------------------------------- */

#define WCD_ANA_BIAS                    0x3001u
#define WCD_ANA_RX_SUPPLIES             0x3008u
#define WCD_ANA_HPH                     0x3009u
#define WCD_ANA_EAR                     0x300au
#define WCD_ANA_EAR_COMPANDER_CTL       0x300bu
#define WCD_BIAS_VBG_FINE_ADJ           0x3029u
#define WCD_MICB1_TEST_CTL_1            0x306bu
#define WCD_MICB2_TEST_CTL_1            0x306eu
#define WCD_MICB3_TEST_CTL_1            0x3071u
#define WCD_CLASSH_MODE_2               0x3098u
#define WCD_CLASSH_MODE_3               0x3099u
#define WCD_FLYBACK_EN                  0x30a4u
#define WCD_FLYBACK_VNEG_CTRL_1         0x30a5u
#define WCD_FLYBACK_VNEG_CTRL_4         0x30a8u
#define WCD_FLYBACK_VNEGDAC_CTRL_2      0x30afu
#define WCD_RX_BIAS_HPH_LOWPOWER        0x30bfu
#define WCD_RX_BIAS_FLYB_BUFF           0x30c7u
#define WCD_HPH_PA_CTL1                 0x30d1u
#define WCD_HPH_SURGE_EN                0x30e2u
#define WCD_SLEEP_CTL                   0x3103u
#define WCD_LDORXTX_CONFIG              0x312au
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_L  0x3133u
#define WCD_HPH_NEW_INT_PA_MISC2        0x3138u
#define WCD_CHIP_ID0                    0x3401u
#define WCD_CHIP_ID1                    0x3402u
#define WCD_CHIP_ID2                    0x3403u
#define WCD_CHIP_ID3                    0x3404u
#define WCD_CDC_ANA_CLK_CTL             0x3408u
#define WCD_CDC_DIG_CLK_CTL             0x3409u
#define WCD_CDC_RX0_CTL                 0x340du
#define WCD_CDC_RX1_CTL                 0x340eu
#define WCD_CDC_RX2_CTL                 0x340fu
#define WCD_CDC_COMP_CTL_0              0x3414u
#define WCD_CDC_HPH_GAIN_CTL            0x344eu
#define WCD_CDC_EAR_PATH_CTL            0x3450u
#define WCD_PDM_WD_CTL0                 0x3465u
#define WCD_INTR_MASK_0                 0x346bu
#define WCD_INTR_LEVEL_0                0x3474u
#define WCD_EFUSE_REG_0                 0x34b0u

static bool
wcd_put(uint16_t reg, uint8_t val, uint8_t check)
{
	uint8_t back = 0;

	if (broken || tx_swr.dev_num == 0) {
		return false;
	}
	swr_wr(&tx_swr, tx_swr.dev_num, reg, val);
	if (check == 0) {
		return true;
	}
	if (!swr_rd(&tx_swr, tx_swr.dev_num, reg, &back) || (back & check) != (val & check)) {
		say("earpiece: WCD9375 0x%04x <- 0x%02x, reads 0x%02x\n", reg, val, back);
		return false;
	}
	return true;
}

static bool
wcd_bits(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;

	if (broken || tx_swr.dev_num == 0 || !swr_rd(&tx_swr, tx_swr.dev_num, reg, &cur)) {
		return false;
	}
	if ((cur & mask) == (val & mask)) {
		return true;
	}
	return wcd_put(reg, (uint8_t)((cur & ~mask) | (val & mask)), mask);
}

/* Read-modify-write without verification readback, for low-latency start/stop sequences. */
static bool
wcd_bits_fast(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;

	if (broken || tx_swr.dev_num == 0 || !swr_rd(&tx_swr, tx_swr.dev_num, reg, &cur)) {
		return false;
	}
	if ((cur & mask) == (val & mask)) {
		return true;
	}
	return wcd_put(reg, (uint8_t)((cur & ~mask) | (val & mask)), 0);
}

static bool
wcd_init(void)
{
	uint8_t id[4] = { 0 }, efuse = 0;
	unsigned variant;

	for (unsigned i = 0; i < 4; i++) {
		if (!swr_rd(&tx_swr, tx_swr.dev_num, (uint16_t)(WCD_CHIP_ID0 + i), &id[i])) {
			return false;
		}
	}
	(void)swr_rd(&tx_swr, tx_swr.dev_num, WCD_EFUSE_REG_0, &efuse);
	variant = (efuse & 0x1eu) >> 1;
	say("earpiece: WCD937x chip ID %02x %02x %02x %02x (efuse0 %#x, %s)\n",
	    id[0], id[1], id[2], id[3], efuse, variant == 5 ? "WCD9375" : variant == 0 ? "WCD9370" : "variant");

	/* Mask all 20 codec interrupts (8 + 8 + 4 bits) and configure edge-triggered levels */
	if (!wcd_put(WCD_INTR_MASK_0, 0xffu, 0xffu) ||
	    !wcd_put(WCD_INTR_MASK_0 + 1u, 0xffu, 0xffu) ||
	    !wcd_put(WCD_INTR_MASK_0 + 2u, 0x0fu, 0x0fu) ||
	    !wcd_put(WCD_INTR_LEVEL_0, 0x00u, 0xffu) ||
	    !wcd_put(WCD_INTR_LEVEL_0 + 1u, 0x00u, 0xffu) ||
	    !wcd_put(WCD_INTR_LEVEL_0 + 2u, 0x00u, 0x0fu)) {
		return false;
	}
	/* wcd937x_init_reg() */
	if (!wcd_bits(WCD_SLEEP_CTL, 0x0eu, 0x0eu) || !wcd_bits(WCD_SLEEP_CTL, 0x80u, 0x80u)) {
		return false;
	}
	wait_ms(1);
	if (!wcd_bits(WCD_SLEEP_CTL, 0x40u, 0x40u)) {
		return false;
	}
	wait_ms(1);
	if (!wcd_bits(WCD_LDORXTX_CONFIG, 0x10u, 0x00u) ||
	    !wcd_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0u, 0x80u) ||
	    !wcd_bits(WCD_ANA_BIAS, 0x80u, 0x80u) ||
	    !wcd_bits(WCD_ANA_BIAS, 0x40u, 0x40u)) {
		return false;
	}
	wait_ms(10);
	if (!wcd_bits(WCD_ANA_BIAS, 0x40u, 0x00u) ||
	    !wcd_put(WCD_HPH_SURGE_EN, 0xd9u, 0x00u) ||
	    !wcd_put(WCD_MICB1_TEST_CTL_1, 0xfau, 0x00u) ||
	    !wcd_put(WCD_MICB2_TEST_CTL_1, 0xfau, 0x00u) ||
	    !wcd_put(WCD_MICB3_TEST_CTL_1, 0xfau, 0x00u) ||
	    /* RDAC3_MUX = RX1 (bit 0 = 0) */
	    !wcd_bits(WCD_CDC_EAR_PATH_CTL, 0x01u, 0x00u)) {
		return false;
	}
	return true;
}

/* ---- swr1 RX datapath: HPH_L (master port 1, slave DP0) + CLSH (master port 2, slave DP1) ----------- */

static bool
rx_swr_port_config(uint8_t bank, bool set_div2)
{
	uint8_t dev = rx_swr.dev_num;

	if (set_div2) {
		swr_wr(&rx_swr, 0xfu, SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank), 0x01u);
	}
	/* Port 1 / slave DP0 = HPH_L: si=3, off1=0, off2=0, wd_len=1, lane=1, master HCTRL=0xf0 */
	swr_wr(&rx_swr, dev, SWRS_DP_CHANNEL_ENABLE_BANK(0u, bank), 0x01u);
	swr_wr(&rx_swr, dev, SWRS_DP_SAMPLE_CONTROL_1_BANK(0u, bank), 3u);
	swr_wr(&rx_swr, dev, SWRS_DP_OFFSET_CONTROL_1_BANK(0u, bank), 0u);
	swr_wr(&rx_swr, dev, SWRS_DP_OFFSET_CONTROL_2_BANK(0u, bank), 0u);
	swr_wr(&rx_swr, dev, SWRS_DP_BLOCK_CONTROL_1(0u), 1u);
	swr_wr(&rx_swr, dev, SWRS_DP_LANE_CONTROL_BANK(0u, bank), 1u);

	if (!blk_put(&rx_swr.blk, "DP1 PORT_CTRL", SWRM_DP_PORT_CTRL_BANK(1u, bank), (0x01u << 24) | 3u, 0xffffffffu) ||
	    !blk_put(&rx_swr.blk, "DP1 PORT_CTRL_2", SWRM_DP_PORT_CTRL_2_BANK(1u, bank), 1u, 0xffu) ||
	    !blk_put(&rx_swr.blk, "DP1 BLOCK_CTRL_1", SWRM_DP_BLOCK_CTRL_1(1u), 1u, 0xffu) ||
	    !blk_put(&rx_swr.blk, "DP1 PORT_HCTRL", SWRM_DP_PORT_HCTRL_BANK(1u, bank), 0xf0u, 0)) {
		return false;
	}

	/* Port 2 / slave DP1 = CLSH: si=31, off1=0, off2=0, hstart=3, hstop=6, wd_len=7, bp_mode=0, lane=0 */
	swr_wr(&rx_swr, dev, SWRS_DP_CHANNEL_ENABLE_BANK(1u, bank), 0x01u);
	swr_wr(&rx_swr, dev, SWRS_DP_SAMPLE_CONTROL_1_BANK(1u, bank), 31u);
	swr_wr(&rx_swr, dev, SWRS_DP_OFFSET_CONTROL_1_BANK(1u, bank), 0u);
	swr_wr(&rx_swr, dev, SWRS_DP_OFFSET_CONTROL_2_BANK(1u, bank), 0u);
	swr_wr(&rx_swr, dev, SWRS_DP_HCONTROL_BANK(1u, bank), (3u << 4) | 6u);
	swr_wr(&rx_swr, dev, SWRS_DP_BLOCK_CONTROL_1(1u), 7u);
	swr_wr(&rx_swr, dev, SWRS_DP_BLOCK_CONTROL_3_BANK(1u, bank), 0u);
	swr_wr(&rx_swr, dev, SWRS_DP_LANE_CONTROL_BANK(1u, bank), 0u);

	return blk_put(&rx_swr.blk, "DP2 PORT_CTRL", SWRM_DP_PORT_CTRL_BANK(2u, bank), (0x01u << 24) | 31u, 0xffffffffu) &&
	       blk_put(&rx_swr.blk, "DP2 PORT_CTRL_2", SWRM_DP_PORT_CTRL_2_BANK(2u, bank), 0u, 0xffu) &&
	       blk_put(&rx_swr.blk, "DP2 BLOCK_CTRL_1", SWRM_DP_BLOCK_CTRL_1(2u), 7u, 0xffu) &&
	       blk_put(&rx_swr.blk, "DP2 PORT_HCTRL", SWRM_DP_PORT_HCTRL_BANK(2u, bank), (6u << 4) | 3u, 0) &&
	       blk_put(&rx_swr.blk, "DP2 BLOCK_CTRL3", SWRM_DP_BLOCK_CTRL3_BANK(2u, bank), 0u, 0xffu);
}

static bool
rx_swr_datapath_on(void)
{
	uint8_t bank = (blk_rd(&rx_swr.blk, SWRM_MCP_STATUS) & 1u) ? 0u : 1u;
	uint8_t now_bank;
	uint32_t frame;

	if (!blk_put(&rx_swr.blk, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) ||
	    !rx_swr_port_config(bank, true)) {
		return false;
	}
	/* 50 rows (1 << 3), 16 cols (7), bus clk 9.6 MHz (div=0), ssp = (9.6M*2)/(50*16*4000) = 6 -> (6-1)<<16 */
	frame = (blk_rd(&rx_swr.blk, SWRM_MCP_FRAME_CTRL_BANK(bank)) & ~0xff07ffu) |
	    (1u << 3) | 7u | (0u << 8) | ((6u - 1u) << 16);
	if (!blk_put(&rx_swr.blk, "MCP_FRAME_CTRL 50x16", SWRM_MCP_FRAME_CTRL_BANK(bank), frame, 0xff07ffu)) {
		return false;
	}
	swr_broadcast(&rx_swr, SWRS_SCP_FRAME_CTRL_BANK(bank), (1u << 3) | 7u);
	now_bank = (uint8_t)(blk_rd(&rx_swr.blk, SWRM_MCP_STATUS) & 1u);
	if (now_bank != bank) {
		say("earpiece: swr1 bank switch failed (wanted %u, now %u)\n", bank, now_bank);
		return false;
	}
	/* Mirror port config into the now-inactive bank */
	if (!rx_swr_port_config(bank ? 0u : 1u, false)) {
		return false;
	}
	say("earpiece: swr1 RX datapath active on bank %u (50x16, 9.6 MHz; HPH_L + CLSH)\n", now_bank);
	return true;
}

/* ---- WCD9375 Class-H (CLS_H_HIFI) + EAR PA power control -------------------------------------------- */

static void
earpiece_fault(const char *why)
{
	if (broken) {
		return;
	}
	broken = true;
	started = false;
	say("earpiece: %s: earpiece shut down and held in reset (bottom speaker unaffected)\n", why);
	if (rx_macro.base != 0) {
		wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) | 0x10u);
	}
	reset_pin_low_now();
}

static bool
clsh_hifi_on(void)
{
	/* wcd_clsh_state_ear(..., true, CLS_H_HIFI): HIFI buck + HIFI flyback for clean earpiece headroom */
	if (!wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x06u, 0x04u) ||
	    !wcd_bits_fast(WCD_FLYBACK_VNEG_CTRL_4, 0xf0u, 0x80u) ||
	    !wcd_bits_fast(WCD_FLYBACK_VNEGDAC_CTRL_2, 0xe0u, 0xa0u)) {
		return false;
	}
	wait_us(110);
	if (!wcd_bits_fast(WCD_CLASSH_MODE_3, 0x02u, 0x02u) ||
	    !wcd_put(WCD_CLASSH_MODE_2, 0x1cu, 0x00u) ||
	    !wcd_bits_fast(WCD_FLYBACK_VNEG_CTRL_1, 0xe0u, 0xe0u) ||
	    !wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x40u, 0x40u)) {
		return false;
	}
	wait_us(110);
	if (!wcd_bits_fast(WCD_FLYBACK_VNEGDAC_CTRL_2, 0xe0u, 0xe0u)) {
		return false;
	}
	wait_us(550);
	if (!wcd_put(WCD_RX_BIAS_FLYB_BUFF, 0xaau, 0x00u)) {
		return false;
	}
	wait_us(110);
	if (!wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x88u, 0x88u)) {
		return false;
	}
	wait_us(550);
	if (!wcd_bits_fast(WCD_CLASSH_MODE_3, 0x02u, 0x00u) ||
	    !wcd_put(WCD_CLASSH_MODE_2, 0x3au, 0x00u)) {
		return false;
	}
	wait_us(550);
	return wcd_bits(WCD_ANA_HPH, 0x0cu, 0x08u);       /* CLS_H_HIFI */
}

static void
clsh_hifi_off(void)
{
	/* wcd_clsh_state_ear(..., false, CLS_H_NORMAL) */
	(void)wcd_bits_fast(WCD_ANA_HPH, 0x0cu, 0x00u);
	(void)wcd_bits_fast(WCD_FLYBACK_VNEG_CTRL_1, 0xe0u, 0xe0u);
	(void)wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x40u, 0x00u);
	wait_us(110);
	(void)wcd_bits_fast(WCD_FLYBACK_VNEGDAC_CTRL_2, 0xe0u, 0xe0u);
	wait_us(550);
	(void)wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x80u, 0x00u);
	wait_us(550);
	(void)wcd_put(WCD_CLASSH_MODE_2, 0x3au, 0x00u);
	wait_us(550);
	(void)wcd_bits_fast(WCD_HPH_NEW_INT_PA_MISC2, 0x20u, 0x00u);
	(void)wcd_bits_fast(WCD_RX_BIAS_HPH_LOWPOWER, 0xf0u, 0x80u);
	(void)wcd_bits_fast(WCD_HPH_PA_CTL1, 0x0eu, 0x06u);
	(void)wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x0cu, 0x00u);
	(void)wcd_bits_fast(WCD_FLYBACK_VNEG_CTRL_4, 0xf0u, 0x70u);
}

/* ---- public lifecycle API --------------------------------------------------------------------------- */

bool
miatoll_earpiece_prepare(void)
{
	if (!miatoll_earpiece_enabled()) {
		return false;
	}
	if (prepared) {
		return !broken;
	}
	broken = false;
	if (!supplies_on() || !afe_clocks_on() || !reset_release() || !lpi_pins_on() ||
	    !macro_clocks_on() || !swr_master_on(&tx_swr) || !swr_master_on(&rx_swr) ||
	    !swr_wait_slave(&tx_swr, WCD937X_TX_SLAVE_ID) ||
	    !swr_wait_slave(&rx_swr, WCD937X_RX_SLAVE_ID) ||
	    !wcd_init() || !rx0_path_on() || !rx_swr_datapath_on()) {
		say("earpiece: bring-up failed; falling back to mono bottom speaker\n");
		miatoll_earpiece_teardown();
		return false;
	}
	prepared = true;
	say("earpiece: WCD9375 earpiece ready (CLS_H_HIFI, EAR PA gain index %u, boost +%u.%03u dB, trim -%u.%03u dB)\n",
	    ear_pa_gain, ear_boost / 8u, (ear_boost % 8u) * 125u, ear_trim / 8u, (ear_trim % 8u) * 125u);
	return true;
}

bool
miatoll_earpiece_start(void)
{
	if (!prepared || broken) {
		return false;
	}
	if (started) {
		return true;
	}
	/* Keep Bolero RX0 muted at -84 dB while powering up WCD9375 Class-H and EAR PA */
	if (!blk_bits(&rx_macro, "RX0 mute", RX_RX0_PATH_CTL, 0x10u, 0x10u) ||
	    !blk_put(&rx_macro, "RX0 vol floor", RX_RX0_VOL_CTL, (uint8_t)(int8_t)-84, 0xffu)) {
		earpiece_fault("failed to mute Bolero RX0 before PA start");
		return false;
	}
	vol_db_now = -84;
	/* wcd937x_rx_clk_enable() + wcd937x_codec_ear_dac_event(PRE_PMU) */
	if (!wcd_bits_fast(WCD_CDC_DIG_CLK_CTL, 0x09u, 0x09u) ||
	    !wcd_bits_fast(WCD_CDC_ANA_CLK_CTL, 0x03u, 0x03u) ||
	    !wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x01u, 0x01u) ||
	    !wcd_bits_fast(WCD_CDC_RX0_CTL, 0x40u, 0x00u) ||
	    !wcd_bits_fast(WCD_CDC_RX1_CTL, 0x40u, 0x00u) ||
	    !wcd_bits_fast(WCD_CDC_RX2_CTL, 0x40u, 0x00u) ||
	    !wcd_bits_fast(WCD_CDC_HPH_GAIN_CTL, 0x04u, 0x04u) ||
	    !wcd_bits_fast(WCD_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x0fu, 0x02u) ||
	    !wcd_bits_fast(WCD_CDC_COMP_CTL_0, 0x02u, 0x02u)) {
		earpiece_fault("failed to enable WCD9375 RX clocks and RDAC3");
		return false;
	}
	wait_ms(5);
	if (!wcd_bits_fast(WCD_FLYBACK_EN, 0x04u, 0x00u) || !clsh_hifi_on()) {
		earpiece_fault("failed to enable WCD9375 Class-H");
		return false;
	}
	/* wcd937x_codec_enable_ear_pa(PRE_PMU) + ANA_EAR bit 7 + 6 ms settle + unmute RX0 */
	if (!wcd_bits_fast(WCD_PDM_WD_CTL0, 0x17u, 0x13u) ||
	    !wcd_bits_fast(WCD_ANA_EAR_COMPANDER_CTL, 0xfcu, (uint8_t)(0x80u | ((ear_pa_gain & 0x1fu) << 2))) ||
	    !wcd_bits(WCD_ANA_EAR, 0x80u, 0x80u)) {
		earpiece_fault("failed to enable WCD9375 EAR PA");
		return false;
	}
	wait_ms(6);
	if (!blk_bits(&rx_macro, "RX0 unmute", RX_RX0_PATH_CTL, 0x10u, 0x00u)) {
		earpiece_fault("failed to unmute Bolero RX0");
		return false;
	}
	started = true;
	return true;
}

bool
miatoll_earpiece_volume(uint32_t below, uint32_t step_ms)
{
	int target_db;

	if (!prepared || broken || !started || rx_macro.base == 0) {
		return false;
	}
	if (below >= DARWIN_AUDIO_BELOW_MOST) {
		target_db = -84;
	} else {
		/* Signed eighths of a dB: boost compensates for the smaller earpiece PA vs TAS2562 */
		int32_t net = (int32_t)ear_boost - (int32_t)below - (int32_t)ear_trim;

		target_db = net >= 0 ? (int)((net + 4) / 8) : -(int)((-net + 4) / 8);
		if (target_db < -84) {
			target_db = -84;
		} else if (target_db > EAR_VOL_DB_MAX) {
			target_db = EAR_VOL_DB_MAX;
		}
	}
	while (vol_db_now != target_db) {
		int next;

		if (vol_db_now < target_db) {
			if (vol_db_now < -48) {
				next = target_db < -48 ? target_db : -48;
			} else {
				next = target_db - vol_db_now > 12 ? vol_db_now + 12 : target_db;
			}
		} else {
			if (vol_db_now <= -48) {
				next = target_db;
			} else {
				next = vol_db_now - target_db > 12 ? vol_db_now - 12 : target_db;
			}
		}
		wr(rx_macro.base + RX_RX0_VOL_CTL, (uint8_t)(int8_t)next);
		vol_db_now = next;
		if (vol_db_now != target_db && step_ms != 0) {
			wait_ms(step_ms);
		}
	}
	return true;
}

int
miatoll_earpiece_vol_db(void)
{
	return (prepared && started && !broken) ? vol_db_now : 0;
}

void
miatoll_earpiece_stop(void)
{
	if (!prepared || broken || !started) {
		return;
	}
	/* Smoothly fade digital volume to -84 dB, then mute RX0 before powering down EAR PA */
	(void)miatoll_earpiece_volume(DARWIN_AUDIO_BELOW_MOST, 1);
	if (rx_macro.base != 0) {
		wr(rx_macro.base + RX_RX0_PATH_CTL, rd(rx_macro.base + RX_RX0_PATH_CTL) | 0x10u);
	}
	(void)wcd_bits_fast(WCD_ANA_EAR, 0x80u, 0x00u);
	(void)wcd_bits_fast(WCD_ANA_EAR_COMPANDER_CTL, 0x80u, 0x00u);
	wait_ms(7);
	clsh_hifi_off();
	(void)wcd_bits_fast(WCD_FLYBACK_EN, 0x04u, 0x04u);
	(void)wcd_bits_fast(WCD_PDM_WD_CTL0, 0x17u, 0x00u);
	/* wcd937x_rx_clk_disable() + wcd937x_codec_ear_dac_event(POST_PMD) */
	(void)wcd_bits_fast(WCD_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x0fu, 0x01u);
	(void)wcd_bits_fast(WCD_ANA_RX_SUPPLIES, 0x01u, 0x00u);
	(void)wcd_bits_fast(WCD_CDC_ANA_CLK_CTL, 0x03u, 0x00u);
	(void)wcd_bits_fast(WCD_CDC_DIG_CLK_CTL, 0x01u, 0x00u);
	started = false;
}

void
miatoll_earpiece_teardown(void)
{
	if (started) {
		miatoll_earpiece_stop();
	}
	rx0_path_off();
	swr_master_off(&rx_swr);
	swr_master_off(&tx_swr);
	macro_clocks_off();
	reset_restore();
	lpi_pins_restore();
	afe_clocks_off();
	supplies_off();
	prepared = false;
	started = false;
	broken = false;
}

void
miatoll_earpiece_quiesce(void)
{
	if (tlmm_west.base != 0 && (prepared || rst_taken)) {
		leaving = true;
		reset_pin_low_now();
	}
}
