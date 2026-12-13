/*
 * Driver for Synopsys DesignWare MAC
 *
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dwmac_plat, CONFIG_ETHERNET_LOG_LEVEL);

#define DT_DRV_COMPAT espressif_esp32_eth

#include <sys/types.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <stdlib.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>

#include "eth_dwmac_priv.h"

#include <esp_mac.h>
#include <hal/emac_ll.h>

#include "../eth_esp32_priv.h"

#if defined(CONFIG_SOC_SERIES_ESP32S31)
#include <esp_clk_tree.h>
#include <zephyr/dt-bindings/clock/esp32s31_clock.h>
#define ESP_RGMII_SUPPORTED 1
#else
#define ESP_RGMII_SUPPORTED 0
#endif

#define ESP_PHY_IS_RGMII DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rgmii)

/* The S31's EMAC pads and clocks are only set up for RGMII; the others have no RGMII. */
BUILD_ASSERT(ESP_RGMII_SUPPORTED ? ESP_PHY_IS_RGMII
				 : (DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rmii) ||
				    DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, mii)),
	     "Unsupported PHY interface type. ESP32-S31 supports only RGMII, ESP32 and ESP32-P4 "
	     "only RMII and MII.");

/*
 * The DMA bus master interface is 32 bit wide on the ESP32 and ESP32-P4 and 64 bit wide on the
 * ESP32-S31, where the DMA ignores the low three bits of the descriptor list addresses.
 */
#if defined(CONFIG_SOC_SERIES_ESP32S31)
#define DATA_BUS_WIDTH 64
#else
#define DATA_BUS_WIDTH 32
#endif

DWMAC_ASSERT_BUFFER_ALIGNMENT(DATA_BUS_WIDTH);

#if !ESP_PHY_IS_RGMII
PINCTRL_DT_INST_DEFINE(0);
#endif

#if defined(CONFIG_SOC_SERIES_ESP32S31)
/*
 * MMC counters read by "net stats" with CONFIG_NET_STATISTICS_ETHERNET_VENDOR: frames the MAC
 * saw (RX good/bad), CRC and alignment errors point at RGMII timing, TX underflow at DMA.
 */
#define ESP_MMC_COUNTERS(X)                                                                        \
	X(TX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(TX_PACKET_COUNT_GOOD_BAD)                                                                \
	X(TX_BROADCAST_PACKETS_GOOD)                                                               \
	X(TX_MULTICAST_PACKETS_GOOD)                                                               \
	X(TX_UNDERFLOW_ERROR_PACKETS)                                                              \
	X(TX_PAUSE_PACKETS)                                                                        \
	X(RX_PAUSE_PACKETS)                                                                        \
	X(TX_CARRIER_ERROR_PACKETS)                                                                \
	X(RX_PACKETS_COUNT_GOOD_BAD)                                                               \
	X(RX_OCTET_COUNT_GOOD_BAD)                                                                 \
	X(RX_BROADCAST_PACKETS_GOOD)                                                               \
	X(RX_MULTICAST_PACKETS_GOOD)                                                               \
	X(RX_CRC_ERROR_PACKETS)                                                                    \
	X(RX_ALIGNMENT_ERROR_PACKETS)                                                              \
	X(RX_RUNT_ERROR_PACKETS)                                                                   \
	X(RX_JABBER_ERROR_PACKETS)                                                                 \
	X(RX_UNICAST_PACKETS_GOOD)                                                                 \
	X(RX_LENGTH_ERROR_PACKETS)                                                                 \
	X(RX_FIFO_OVERFLOW_PACKETS)                                                                \
	X(RX_RECEIVE_ERROR_PACKETS)

DWMAC_MMC_COUNTERS_DEFINE(esp_mmc, ESP_MMC_COUNTERS);
#define ESP_MMC_CONFIG_INIT DWMAC_MMC_CONFIG_INIT(esp_mmc)
#else
#define ESP_MMC_CONFIG_INIT
#endif

#if ESP_PHY_IS_RGMII
#define ESP_REF_MHZ  CONFIG_ETH_ESP32_DWC_RGMII_REF_MHZ
#define ESP_PHY_NODE DT_INST_PHANDLE(0, phy_handle)

/* emac_ll_ref_clock_select() sources: 0 MPLL, 1 CPLL, 2 APLL */
#define ESP_EMAC_REF_CLK_APLL 2

/* The 8 bit TX clock divider holds div - 1 */
#define ESP_RGMII_DIV_MAX 256U
/* Clock tolerance as in ESP-IDF for RGMII */
#define ESP_RGMII_TOL_PPM 100U
#define ESP_RGMII_HZ_10M  2500000U

/* The 25 MHz steps the APLL can make exactly (numerator 400, 450, ... 500 MHz) */
BUILD_ASSERT(ESP_REF_MHZ >= 25 && ESP_REF_MHZ <= 125 && ESP_REF_MHZ % 25 == 0,
	     "CONFIG_ETH_ESP32_DWC_RGMII_REF_MHZ must be 25, 50, 75, 100 or 125");

/* The TX clock is the APLL output divided by a link speed dependent divider */
static uint32_t esp_rgmii_ref_hz;

static bool esp_rgmii_hz_close(uint32_t real, uint32_t want)
{
	uint64_t diff = abs((int)real - (int)want);

	return diff * 1000000U <= (uint64_t)want * ESP_RGMII_TOL_PPM;
}

/* Undo esp_rgmii_ref_clock_init() */
static void esp_rgmii_ref_clock_release(void)
{
	emac_ll_ref_clock_enable(NULL, false);
	(void)esp_clk_tree_enable_src(SOC_MOD_CLK_APLL, false);
}

/*
 * APLL = 40 MHz * (4 + sdm2 + sdm1/256 + sdm0/65536) / (2 * (o_div + 2)), with the numerator in
 * 350..500 MHz, so the output is 5.3 to 125 MHz. 25 MHz is exact (numerator 400 MHz), 125 MHz
 * uses the top of the range (numerator 500 MHz). Neither the CPU, flash nor USB use the APLL.
 */
static int esp_rgmii_ref_clock_init(void)
{
	uint32_t real = 0;
	esp_err_t err;

	err = esp_clk_tree_enable_src(SOC_MOD_CLK_APLL, true);
	if (err != ESP_OK) {
		LOG_ERR("RGMII ref clock: cannot acquire the APLL (%d)", err);
		return -EIO;
	}

	/*
	 * INVALID_STATE: the APLL is already in use by someone else, which is fine when it runs at
	 * the frequency we want.
	 */
	err = esp_clk_tree_src_set_freq_hz(SOC_MOD_CLK_APLL, MHZ(ESP_REF_MHZ), &real);
	if ((err != ESP_OK && err != ESP_ERR_INVALID_STATE) || real == 0U ||
	    !esp_rgmii_hz_close(real, MHZ(ESP_REF_MHZ))) {
		LOG_ERR("RGMII ref clock: APLL to %u MHz failed (%d, now %u Hz)", ESP_REF_MHZ, err,
			real);
		(void)esp_clk_tree_enable_src(SOC_MOD_CLK_APLL, false);
		return -EIO;
	}
	esp_rgmii_ref_hz = real;

	emac_ll_ref_clock_select(NULL, ESP_EMAC_REF_CLK_APLL);
	emac_ll_ref_clock_enable(NULL, true);

	LOG_INF("RGMII ref clock: APLL %u Hz, 1000 Mb/s TX clock %s", real,
		(real % MHZ(125)) == 0 ? "possible" : "not possible");

	return 0;
}

static int esp_rgmii_set_tx_clock(enum phy_link_speed speed)
{
	uint32_t out_hz;
	uint32_t div;

	if (PHY_LINK_IS_SPEED_1000M(speed)) {
		out_hz = MHZ(125);
	} else if (PHY_LINK_IS_SPEED_100M(speed)) {
		out_hz = MHZ(25);
	} else {
		out_hz = ESP_RGMII_HZ_10M;
	}

	div = esp_rgmii_ref_hz / out_hz;
	if (div == 0U || div > ESP_RGMII_DIV_MAX ||
	    !esp_rgmii_hz_close(esp_rgmii_ref_hz / div, out_hz)) {
		LOG_DBG("RGMII TX clock %u Hz not possible from %u Hz", out_hz, esp_rgmii_ref_hz);
		return -ERANGE;
	}

	emac_ll_ref_clock_div(NULL, div - 1U);
	LOG_DBG("RGMII TX clock %u Hz / %u = %u Hz", esp_rgmii_ref_hz, div, esp_rgmii_ref_hz / div);

	return 0;
}

int dwmac_platform_set_link_speed(const struct device *dev, enum phy_link_speed speed)
{
	ARG_UNUSED(dev);

	return esp_rgmii_set_tx_clock(speed);
}

#if DT_NODE_HAS_PROP(ESP_PHY_NODE, reset_gpios)
/*
 * Release the PHY from reset before the MAC's DMA soft reset: that reset needs the PHY's RX_CLK.
 * The PHY driver resets it again when it initializes.
 */
static int esp_phy_reset_release(void)
{
	static const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(ESP_PHY_NODE, reset_gpios);
	const uint32_t assert_us = DT_PROP_OR(ESP_PHY_NODE, reset_assert_duration_us, 10000);
	const uint32_t settle_ms = DT_PROP_OR(ESP_PHY_NODE, reset_deassertion_timeout_ms, 100);
	int ret;

	if (!gpio_is_ready_dt(&rst)) {
		LOG_ERR("PHY reset GPIO not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure the PHY reset pin (%d)", ret);
		return ret;
	}

	k_busy_wait(assert_us);

	ret = gpio_pin_set_dt(&rst, 0);
	if (ret < 0) {
		LOG_ERR("Failed to release the PHY reset pin (%d)", ret);
		return ret;
	}

	k_msleep(settle_ms);

	return 0;
}
#endif

/* PHY reset, pads and clocks, in this order. On failure nothing stays acquired. */
static int esp_rgmii_init(void)
{
	const int set = DT_INST_PROP(0, espressif_rgmii_pad_set);
	int ret;

#if DT_NODE_HAS_PROP(ESP_PHY_NODE, reset_gpios)
	ret = esp_phy_reset_release();
	if (ret < 0) {
		return ret;
	}
#endif
	ret = esp32_emac_iomux_init_rgmii(set);
	if (ret != 0) {
		LOG_ERR("RGMII pad set %d has no pad for a signal", set);
		return -EIO;
	}

	ret = esp_rgmii_ref_clock_init();
	if (ret != 0) {
		return ret;
	}

	/* start at 100 Mb/s, retimed at link up by dwmac_platform_set_link_speed() */
	ret = esp_rgmii_set_tx_clock(LINK_FULL_100BASE);
	if (ret != 0) {
		LOG_ERR("RGMII TX clock for 100 Mb/s not possible from %u Hz", esp_rgmii_ref_hz);
		esp_rgmii_ref_clock_release();
		return ret;
	}

	return 0;
}
#endif /* ESP_PHY_IS_RGMII */

#ifdef CONFIG_SOC_SERIES_ESP32
#define EMAC_EXT_ADDR (&EMAC_EXT)
#else
#define EMAC_EXT_ADDR (NULL)
#endif

#if ESP_PHY_IS_RGMII
void dwmac_bus_deinit(const struct device *dev)
{
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	const struct dwmac_config *cfg = dev->config;

	(void)clock_control_off(cfg->clock, cfg->ptp_clk);
#else
	ARG_UNUSED(dev);
#endif
	/*
	 * The bus clock stays on: the PHY driver and the statistics still access EMAC registers
	 * after a failed probe.
	 */
	esp_rgmii_ref_clock_release();
}
#endif

int dwmac_bus_init(const struct device *dev)
{
	const struct dwmac_config *cfg = dev->config;
#if !ESP_PHY_IS_RGMII
	const struct pinctrl_dev_config *pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0);
#endif
	int ret;

	ret = clock_control_on(cfg->clock, cfg->mac_clk);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("Failed to setup ethernet clock");
		return ret;
	}

#if ESP_PHY_IS_RGMII
	ret = esp_rgmii_init();
	if (ret != 0) {
		return ret;
	}
	emac_ll_clock_enable_rgmii(EMAC_EXT_ADDR);
	/* let the clock settings reach the pads before the DMA soft reset */
	k_busy_wait(100);
#else
	if (DT_INST_ENUM_HAS_VALUE(0, phy_connection_type, rmii)) {
		int rmii_clk_gpio = -1;

		ret = esp32_emac_iomux_init_rmii_pinctrl(pcfg, &rmii_clk_gpio);
		if (ret != 0) {
			return -EIO;
		}
#if DT_INST_NODE_HAS_PROP(0, ref_clk_output_gpios)
		BUILD_ASSERT(DT_INST_GPIO_PIN(0, ref_clk_output_gpios) == 0 ||
				     DT_INST_GPIO_PIN(0, ref_clk_output_gpios) == 16 ||
				     DT_INST_GPIO_PIN(0, ref_clk_output_gpios) == 17,
			     "Only GPIO0/16/17 are allowed as a GPIO REF_CLK source!");
		int ref_clk_gpio = DT_INST_GPIO_PIN(0, ref_clk_output_gpios);

		esp32_emac_iomux_rmii_clk_output(ref_clk_gpio);

		/* Configure REF_CLK output when GPIO0 is used */
		if (ref_clk_gpio == 0) {
			REG_SET_FIELD(PIN_CTRL, CLK_OUT1, 6);
		}

		emac_ll_clock_enable_rmii_output(EMAC_EXT_ADDR);
		esp_clk_tree_enable_src(SOC_MOD_CLK_APLL, true);
		ret = esp32_emac_config_apll_clock();
		if (ret != 0) {
			return -EIO;
		}
#else
		esp32_emac_iomux_rmii_clk_input(rmii_clk_gpio);
		emac_ll_clock_enable_rmii_input(EMAC_EXT_ADDR);
#endif
	} else { /* phy_connection_type: mii */
		esp32_emac_iomux_init_mii();
		emac_ll_clock_enable_mii(EMAC_EXT_ADDR);
	}
#endif /* ESP_PHY_IS_RGMII */

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	ret = clock_control_on(cfg->clock, cfg->ptp_clk);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("Failed to setup PTP reference clock");
#if ESP_PHY_IS_RGMII
		dwmac_bus_deinit(dev);
#endif
		return ret;
	}
#endif

	return 0;
}

#define DESCRIPTOR_ALIGNMENT ((DATA_BUS_WIDTH) / (BITS_PER_BYTE))

#if defined(CONFIG_NOCACHE_MEMORY)
#define __desc_mem __nocache_noinit __aligned(DESCRIPTOR_ALIGNMENT)
#else
#define __desc_mem __noinit __aligned(DESCRIPTOR_ALIGNMENT)
#endif

static struct dwmac_dma_desc dwmac_tx_descs[NB_TX_DESCS] __desc_mem;
static struct dwmac_dma_desc dwmac_rx_descs[NB_RX_DESCS] __desc_mem;

int dwmac_platform_init(const struct device *dev)
{
	const struct net_eth_mac_config mac_cfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(0);
	struct dwmac_priv *p = dev->data;
	int ret;

	/*
	 * Mixed bursts as in ESP-IDF (emac_hal_init_dma_default()), not fixed bursts: with FB set
	 * and no BLEN bit in the AXI bus mode register the AXI master issues single beats only,
	 * too slow for PSRAM, and a frame underflows the TX FIFO.
	 */
	DWMAC_REG_WRITE(DWMAC_DMABMR, DWMAC_DMABMR_AAL | DWMAC_DMABMR_MB);

	p->tx_descs = dwmac_tx_descs;
	p->rx_descs = dwmac_rx_descs;

#if defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_SOC_SERIES_ESP32S31)
	/*
	 * Deactivates store and forward mode for rx and tx: the TX threshold below starts a frame
	 * early. The S31's TX FIFO takes a whole 1442 B frame (store and forward works there,
	 * measured), so the TX checksum offload of ETH_DWC_ETHER_TX_HW_CHECKSUM is possible.
	 */
	/* Enable OSF (Operate on Second Frame) to improve performance */
	DWMAC_REG_WRITE(DWMAC_DMAOMR,
			DWMAC_DMAOMR_OSF | FIELD_PREP(DWMAC_DMAOMR_RTC, 0x3) |
			FIELD_PREP(DWMAC_DMAOMR_TTC, CONFIG_ETH_ESP32_DWC_TX_THRESHOLD));
#endif

#ifdef CONFIG_SOC_SERIES_ESP32S31
	/*
	 * Mask the RGMII link status interrupt: dwmac_isr() only acknowledges the DMA status, so
	 * it would be raised again and again.
	 */
	DWMAC_REG_WRITE(DWMAC_MACIMR, DWMAC_MACIMR_RGSMIIIM);
#endif

	/* Configure ISR */
	ret = esp_intr_alloc(DT_INST_IRQ_BY_IDX(0, 0, irq),
			     ESP_PRIO_TO_FLAGS(DT_INST_IRQ_BY_IDX(0, 0, priority)) |
				     ESP_INT_FLAGS_CHECK(DT_INST_IRQ_BY_IDX(0, 0, flags)),
			     (intr_handler_t)dwmac_isr, (void *)(uintptr_t)dev, NULL);
	if (ret != 0) {
		return -EIO;
	}

	ret = net_eth_mac_load(&mac_cfg, p->mac_addr);
	if (ret == -ENODATA) {
		if (esp_read_mac(p->mac_addr, ESP_MAC_ETH) != ESP_OK) {
			ret = -EIO;
		} else {
			ret = 0;
		}
	}

	if (ret < 0) {
		LOG_ERR("Failed to load MAC address (%d)", ret);
		return ret;
	}

	LOG_DBG("MAC address %02x:%02x:%02x:%02x:%02x:%02x", p->mac_addr[0], p->mac_addr[1],
		p->mac_addr[2], p->mac_addr[3], p->mac_addr[4], p->mac_addr[5]);

	return 0;
}

static const struct dwmac_config dwmac_config = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.phy_dev = DEVICE_DT_GET(DT_INST_PHANDLE(0, phy_handle)),
	.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(0)),
	.mac_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(0, offset),
	ESP_MMC_CONFIG_INIT
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	.ptp_clock = DEVICE_DT_GET(DT_INST_CHILD(0, ptp_clock)),
	.ptp_clk = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(0, ptp, offset),
#endif
};

static struct dwmac_priv dwmac_instance;

ETH_NET_DEVICE_DT_INST_DEFINE(0, dwmac_probe, NULL, &dwmac_instance, &dwmac_config,
			      CONFIG_ETH_INIT_PRIORITY, &dwmac_api, NET_ETH_MTU);
