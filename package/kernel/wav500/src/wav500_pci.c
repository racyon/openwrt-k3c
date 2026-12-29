// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Blue Cave OpenWrt Bringup Contributors
 *
 * Intel / Lantiq WAV500 (WAV514/WAV524, gen5b) cfg80211 driver.
 * Hardware register, CHI, and UMI protocol details derived from
 * Intel/Lantiq/ASUS GPL-2.0 vendor sources.
 *
 * PCIe probe, BAR0 MMIO, hardware reset/PLL bring-up,
 * runtime firmware loader (/lib/firmware/wav500/), and CHI_MAGIC handshake.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/hwmon.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/thermal.h>
#include <net/cfg80211.h>

#include "wav500.h"
#ifdef WAV500_DC
#include "wav500_dc_umt.h"
#endif

/* Phicomm K3C: PCIe domain 0 is the 5GHz radio, domain 1 is 2.4GHz */
static int domain_5g;
module_param(domain_5g, int, 0444);
MODULE_PARM_DESC(domain_5g, "PCI domain index of the 5GHz radio");

/* Phicomm K3C: 3x3 on chains 1..3 (PSD.bin fields 0x06/0x07 = 0x0E) */
static int ant_mask = 0x0e;
module_param(ant_mask, int, 0444);
MODULE_PARM_DESC(ant_mask, "Populated RF chain mask");

struct wav500_fw_region {
	const char *filename;
	u32 bar0_off;
	u32 max_size;
};

static const struct wav500_fw_region wav500_gen5b_wrx514_fw[] = {
	{ "wav500/ap_upper_gen5b_wrx_514.bin", WAV500_UMAC_IRAM_OFF, WAV500_UMAC_IRAM_MAX_SIZE },
	{ "wav500/ap_lower_gen5b_wrx_514.bin", WAV500_LMAC_IRAM_OFF, WAV500_LMAC_IRAM_MAX_SIZE },
	{ "wav500/tx_sender_gen5b.bin",        WAV500_TX_SENDER_OFF, WAV500_TX_SENDER_MAX_SIZE },
	{ "wav500/host_interface_gen5b.bin",   WAV500_HOST_IF_OFF,   WAV500_HOST_IF_MAX_SIZE },
	{ "wav500/rx_handler_gen5b.bin",       WAV500_RX_HANDLER_OFF, WAV500_RX_HANDLER_MAX_SIZE },
};

static const struct wav500_fw_region wav500_gen5b_wrx500_fw[] = {
	{ "wav500/ap_upper_gen5b_wrx_500.bin", WAV500_UMAC_IRAM_OFF, WAV500_UMAC_IRAM_MAX_SIZE },
	{ "wav500/ap_lower_gen5b_wrx_500.bin", WAV500_LMAC_IRAM_OFF, WAV500_LMAC_IRAM_MAX_SIZE },
	{ "wav500/tx_sender_gen5b.bin",        WAV500_TX_SENDER_OFF, WAV500_TX_SENDER_MAX_SIZE },
	{ "wav500/host_interface_gen5b.bin",   WAV500_HOST_IF_OFF,   WAV500_HOST_IF_MAX_SIZE },
	{ "wav500/rx_handler_gen5b.bin",       WAV500_RX_HANDLER_OFF, WAV500_RX_HANDLER_MAX_SIZE },
};

static void wav500_umac_sec_write(struct wav500_priv *priv, u32 reg, u32 val)
{
	wav500_w32(priv, WAV500_UMAC_SEC_UNLOCK, WAV500_SEC_UNLOCK_KEY1);
	wav500_w32(priv, WAV500_UMAC_SEC_UNLOCK, WAV500_SEC_UNLOCK_KEY2);
	wav500_w32(priv, reg, val);
	wmb();
}

static void wav500_lmac_sec_write(struct wav500_priv *priv, u32 reg, u32 val)
{
	wav500_w32(priv, WAV500_LMAC_SEC_UNLOCK, WAV500_SEC_UNLOCK_KEY1);
	wav500_w32(priv, WAV500_LMAC_SEC_UNLOCK, WAV500_SEC_UNLOCK_KEY2);
	wav500_w32(priv, reg, val);
	wmb();
}

static irqreturn_t wav500_irq_handler(int irq, void *data)
{
	struct wav500_priv *priv = data;
	u32 stat = wav500_r32(priv, WAV500_IRQ_STATUS);
	u32 mask = priv->dp_irq_enabled ? 0x2f : 0x20;

	if (wav500_dc_of(priv) && priv->dp_irq_enabled)
		mask = wav500_dc_irq_mask(priv);

	if (!(stat & mask))
		return IRQ_NONE;

	priv->irq_count++;
	if (wav500_dc_of(priv))
		wav500_dc_note_irq(priv, stat);

	/* Acknowledge UMI/management host interrupt and drain FW->Host ring */
	if (stat & 0x20) {
		wav500_w32(priv, WAV500_IRQ_CLEAR, 1);
		wav500_ipc_poll_rx(priv);
	}

	/* Mask data-path ring IRQs until NAPI poll drains & clears them */
	if (priv->dp_irq_enabled && (stat & mask & 0x0f)) {
		wav500_irq_mask_set(priv, 0x20);
		napi_schedule(&priv->napi);
	}
	return IRQ_HANDLED;
}

void wav500_put_cpus_to_reset(struct wav500_priv *priv)
{
	wav500_lmac_sec_write(priv, WAV500_LMAC_CPU_BOOT_CTRL, 0);
	msleep(20);
	wav500_umac_sec_write(priv, WAV500_UMAC_CPU_BOOT_CTRL, 0);
	msleep(20);
}

static void wav500_release_cpus_from_reset(struct wav500_priv *priv)
{
	wav500_lmac_sec_write(priv, WAV500_LMAC_CPU_BOOT_CTRL, 0x10);
	msleep(10);
	wav500_umac_sec_write(priv, WAV500_UMAC_CPU_BOOT_CTRL, 0x10);
	msleep(10);
}

static void wav500_reset_and_release_ctl(struct wav500_priv *priv)
{
	u32 val;

	/* Hold CPUs in reset first */
	wav500_put_cpus_to_reset(priv);

	/* Clear misc bit 0 */
	val = wav500_r32(priv, WAV500_MAC_CTRL_MISC);
	wav500_w32(priv, WAV500_MAC_CTRL_MISC, val & ~BIT(0));

	/* Release MAC subsystem controllers from reset; 0x0810 is gen5b/B11 */
	wav500_w32(priv, WAV500_PAS_CTL_EN1, 0xffffffff);
	wav500_w32(priv, WAV500_PAS_CTL_EN0, 0xffffffff);
	wav500_umac_sec_write(priv, WAV500_UMAC_B11_CTRL, 1);
}

static int wav500_init_pll(struct wav500_priv *priv)
{
	u32 val;
	int i;

	val = wav500_r32(priv, WAV500_UMAC_PLL_CTRL);
	wav500_umac_sec_write(priv, WAV500_UMAC_PLL_CTRL, val | 0x80);
	msleep(50);

	val = wav500_r32(priv, WAV500_UMAC_PLL_CTRL);
	wav500_umac_sec_write(priv, WAV500_UMAC_PLL_CTRL, val | 0x180);
	msleep(1);

	for (i = 0; i < 100; i++) {
		if (wav500_r32(priv, WAV500_UMAC_PLL_STAT) & BIT(0))
			break;
		msleep(1);
	}
	if (i == 100) {
		dev_err(&priv->pdev->dev, "PLL lock timeout (stat=0x%08x)\n",
			wav500_r32(priv, WAV500_UMAC_PLL_STAT));
		return -ETIMEDOUT;
	}

	wav500_umac_sec_write(priv, WAV500_UMAC_PLL_CFG0, 0x104);
	wav500_umac_sec_write(priv, WAV500_UMAC_PLL_CFG1, 0x11);
	wav500_umac_sec_write(priv, WAV500_UMAC_CLK_CTRL, 2);
	dev_info(&priv->pdev->dev, "PLL locked and clocks configured\n");
	return 0;
}

#ifdef WAV500_DC
/*
 * DirectConnect bring-up: run the DC host interface firmware on one radio. The
 * buffer manager port, its queue, the datapath endpoint, DMA1TX channel 7 and
 * the UMT it uses exist once, so never on both.
 */
static bool dc_fw_2g;
module_param(dc_fw_2g, bool, 0444);
MODULE_PARM_DESC(dc_fw_2g, "DirectConnect stage 4c trial on the 2.4 GHz radio (the card reads buffer manager port 4; data TX only while dc_port_arm is armed)");
static bool dc_fw_5g;
module_param(dc_fw_5g, bool, 0444);
MODULE_PARM_DESC(dc_fw_5g, "The same trial on the 5 GHz radio; ignored if dc_fw_2g is set");
/* probe78: the only case in which both radios run the DC firmware */
static bool dc_slot2;
module_param(dc_slot2, bool, 0444);
MODULE_PARM_DESC(dc_slot2,
		 "DC probe78: with dc_fw_2g=1 and dc_fw_5g=1, 5 GHz on slot 1 and 2.4 GHz on slot 2 (N)");

/* runs this radio with DirectConnect if asked to */
static int wav500_dc_choose(struct wav500_priv *priv)
{
	bool both = dc_slot2 && dc_fw_2g && dc_fw_5g;
	int slot = both && !priv->is_5ghz;	/* 0: slot 1 */
	struct pci_dev *pdev = priv->pdev;

	wav500_dc_two = both;
	if (dc_slot2 && !both)
		dev_warn(&pdev->dev,
			 "DC6: dc_slot2 needs dc_fw_2g and dc_fw_5g, ignored\n");
	if (!dc_slot2 && priv->is_5ghz && dc_fw_5g && dc_fw_2g)
		dev_warn(&pdev->dev,
			 "DC6: dc_fw_2g is set too, DirectConnect stays on 2.4 GHz\n");
	if (both || (priv->is_5ghz ? dc_fw_5g && !dc_fw_2g : dc_fw_2g))
		return wav500_dc_create(priv, slot);
	return 0;
}
#else
static inline int wav500_dc_choose(struct wav500_priv *priv)
{
	return 0;
}
#endif /* WAV500_DC */

static int wav500_load_fw_regions(struct wav500_priv *priv)
{
	struct device *dev = &priv->pdev->dev;
	const struct wav500_fw_region *table = priv->is_5ghz ?
		wav500_gen5b_wrx500_fw : wav500_gen5b_wrx514_fw;
	size_t count = priv->is_5ghz ?
		ARRAY_SIZE(wav500_gen5b_wrx500_fw) :
		ARRAY_SIZE(wav500_gen5b_wrx514_fw);
	size_t idx;
	int ret;

	for (idx = 0; idx < count; idx++) {
		const struct wav500_fw_region *r = &table[idx];
		const struct firmware *fw;
		const char *name = r->filename;
		const __le32 *src;
		u32 words, i;

		if (wav500_dc_of(priv) && r->bar0_off == WAV500_HOST_IF_OFF)
			name = "wav500/host_interface_gen5b_dc_mode0.bin";
		ret = request_firmware(&fw, name, dev);
		if (ret) {
			dev_err(dev, "missing firmware '%s' (%d)\n",
				name, ret);
			return ret;
		}
		if (fw->size == 0 || fw->size > r->max_size || (fw->size & 3)) {
			dev_err(dev, "invalid size %zu for '%s' (max %u)\n",
				fw->size, name, r->max_size);
			release_firmware(fw);
			return -EINVAL;
		}

		src = (const __le32 *)fw->data;
		words = fw->size / 4;
		for (i = 0; i < words; i++)
			wav500_w32(priv, r->bar0_off + i * 4, le32_to_cpu(src[i]));
		wmb();

		dev_info(dev, "loaded '%s' (%zu B) -> BAR0+0x%06x\n",
			 name, fw->size, r->bar0_off);
		release_firmware(fw);
	}
	return 0;
}

static int wav500_boot_firmware(struct wav500_priv *priv, bool load_psdb)
{
	struct device *dev = &priv->pdev->dev;
	u32 magic = 0, i;
	int ret;

	priv->fw_ready = false;
	priv->pre_activated = false;
	priv->hdk_configured = false;
	priv->calibrated = false;
	priv->napi_empty_polls = 0;
	for (i = 0; i < WAV500_MAX_VAPS; i++) {
		if (priv->vifs[i]) {
			priv->vifs[i]->vap_added = false;
			priv->vifs[i]->vap_activated = false;
			priv->vifs[i]->beacon_set = false;
			priv->vifs[i]->wmm_set = false;
			priv->vifs[i]->ap_started = false;
		}
	}
	priv->dp_irq_enabled = false;
	priv->irq_count = 0;

	/* Mask interrupts and halt CPUs BEFORE freeing DMA rings/buffers */
	wav500_w32(priv, WAV500_IRQ_MASK, 0);
	wav500_put_cpus_to_reset(priv);

	/* Free any previous DMA ring/buffer pools before re-initializing */
	wav500_dma_cleanup_rings(priv);
	priv->dp_inited = false;

	wav500_reset_and_release_ctl(priv);

	ret = wav500_init_pll(priv);
	if (ret)
		return ret;

	/* Clear CHI handshake region in SHRAM and write host efuse/boot size (0xf0) */
	for (i = 0; i < WAV500_CHI_BASE_SIZE; i += 4)
		wav500_w32(priv, WAV500_CHI_BASE_OFF + i, 0);
	wav500_w32(priv, WAV500_CHI_BASE_OFF, 0x000000f0);
	wmb();

	ret = wav500_load_fw_regions(priv);
	if (ret)
		return ret;

	/* Clear pending IRQs, enable PCIe IRQ routing, unmask, and release CPUs */
	wav500_w32(priv, WAV500_IRQ_MASK, 0);
	if (wav500_r32(priv, WAV500_IRQ_STATUS) & 0x20)
		wav500_w32(priv, WAV500_IRQ_CLEAR, 1);
	wav500_w32(priv, WAV500_PCIE_IRQ_EN0,
		   wav500_r32(priv, WAV500_PCIE_IRQ_EN0) | 0xff);
	wav500_w32(priv, WAV500_PCIE_IRQ_EN1,
		   wav500_r32(priv, WAV500_PCIE_IRQ_EN1) | 1);
	/* Enable UMI/management host interrupt only (data-path rings masked until wired) */
	wav500_w32(priv, WAV500_IRQ_MASK, 0x20);
	wmb();

	dev_info(dev, "pre-release: soc_rst=0x%08x chi_c8=0x%08x umac0=0x%08x lmac0=0x%08x\n",
		 wav500_r32(priv, WAV500_SOC_RESET_CTRL),
		 wav500_r32(priv, WAV500_CHI_MAGIC_OFF),
		 wav500_r32(priv, WAV500_UMAC_IRAM_OFF),
		 wav500_r32(priv, WAV500_LMAC_IRAM_OFF));

	wav500_release_cpus_from_reset(priv);

	/* Poll SHRAM CHI_MAGIC (0xbeadfeed) for up to 2 seconds */
	for (i = 0; i < 100; i++) {
		magic = wav500_r32(priv, WAV500_CHI_MAGIC_OFF);
		if (magic == WAV500_CHI_MAGIC ||
		    swab32(magic) == WAV500_CHI_MAGIC)
			break;
		msleep(20);
	}

	priv->chi_magic_seen = magic;
	for (i = 0; i < ARRAY_SIZE(priv->chi_base); i++)
		priv->chi_base[i] = wav500_r32(priv, WAV500_CHI_BASE_OFF + i * 4);

	if (magic == WAV500_CHI_MAGIC || swab32(magic) == WAV500_CHI_MAGIC) {
		u16 mib_st = 0xffff;
		u8 mib_val[8] = { };
		int ipc_ret;

		priv->fw_booted_once = true;
		dev_info(dev,
			 "FW BOOT SUCCESS! CHI_MAGIC=0x%08x irqs=%u irq_stat=0x%08x\n",
			 magic, priv->irq_count,
			 wav500_r32(priv, WAV500_IRQ_STATUS));

		ret = wav500_chi_parse(priv);
		if (ret) {
			wav500_w32(priv, WAV500_IRQ_MASK, 0);
			wav500_put_cpus_to_reset(priv);
			return ret;
		}
		WRITE_ONCE(priv->fw_ready, true);

		ipc_ret = wav500_umi_get_mib(priv, 0x0020, &mib_st,
					     mib_val, sizeof(mib_val));
		if (ipc_ret == 0)
			dev_info(dev,
				 "UMI GET_MIB(0x0020) SUCCESS! status=0x%04x val=%02x %02x %02x %02x irqs=%u cfms=%u inds=%u\n",
				 mib_st, mib_val[0], mib_val[1], mib_val[2], mib_val[3],
				 priv->irq_count, priv->man_cfm_count, priv->man_ind_count);
		else
			dev_warn(dev,
				 "UMI GET_MIB(0x0020) returned %d (irqs=%u cfms=%u inds=%u irq_stat=0x%08x)\n",
				 ipc_ret, priv->irq_count, priv->man_cfm_count,
				 priv->man_ind_count,
				 wav500_r32(priv, WAV500_IRQ_STATUS));

		/* Vendor order: DATA_PATH_INIT -> cal -> HW_DEP_CFG -> ProgModel -> RSSI_CAL -> PSDB */
		ret = wav500_dma_init_rings(priv);
		if (ret) {
			dev_err(dev, "wav500_dma_init_rings failed: %d\n", ret);
			priv->fw_ready = false;
			wav500_w32(priv, WAV500_IRQ_MASK, 0);
			wav500_put_cpus_to_reset(priv);
			return ret;
		}
		wav500_load_cal(priv);
		ret = wav500_umi_hw_dep_cfg(priv, priv->xtal_val ? priv->xtal_val : 0x8c);
		if (ret) {
			dev_err(dev, "HW_DEP_CFG failed (%d), aborting FW boot\n", ret);
			goto err_fw_init;
		}
		ret = wav500_load_progmodel(priv,
			priv->is_5ghz ?
			"wav500/ProgModel_gen5b_A.bin" :
			"wav500/ProgModel_gen5b_BG_wrx5xx.bin");
		if (ret) {
			dev_err(dev, "ProgModel load failed (%d), aborting FW boot\n", ret);
			goto err_fw_init;
		}
		wav500_umi_send_rssi_cal(priv);
		if (load_psdb) {
			ret = wav500_load_psdb(priv);
			if (ret) {
				dev_err(dev, "PSD.bin load failed (%d), aborting FW boot\n", ret);
				goto err_fw_init;
			}
		}
		return 0;

err_fw_init:
		WRITE_ONCE(priv->fw_ready, false);
		wav500_w32(priv, WAV500_IRQ_MASK, 0);
		wav500_put_cpus_to_reset(priv);
		wav500_dma_cleanup_rings(priv);
		return ret;
	}

	dev_err(dev,
		"CHI_MAGIC timeout: got 0x%08x (irqs=%u, irq_stat=0x%08x, umac_boot=0x%08x, lmac_boot=0x%08x)\n",
		magic, priv->irq_count,
		wav500_r32(priv, WAV500_IRQ_STATUS),
		wav500_r32(priv, WAV500_UMAC_CPU_BOOT_CTRL),
		wav500_r32(priv, WAV500_LMAC_CPU_BOOT_CTRL));
	for (i = 0; i < ARRAY_SIZE(priv->chi_base); i++) {
		if (priv->chi_base[i])
			dev_err(dev, "  SHRAM+0x%02x = 0x%08x\n", i * 4, priv->chi_base[i]);
	}
	return -ETIMEDOUT;
}

int wav500_boot_fw(struct wav500_priv *priv)
{
	int ret;

	mutex_lock(&priv->fw_boot_lock);
	if (priv->fw_ready) {
		ret = 0;
		goto out;
	}
	if (priv->fw_booted_once) {
		dev_err(&priv->pdev->dev,
			"fw_boot: refusing runtime re-boot after firmware fault; reboot the device instead\n");
		ret = -EBUSY;
		goto out;
	}
	ret = wav500_boot_firmware(priv, true);
out:
	mutex_unlock(&priv->fw_boot_lock);
	return ret;
}

static ssize_t fw_boot_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct wav500_priv *priv = pci_get_drvdata(pdev);
	int val = 1, ret;

	if (kstrtoint(buf, 0, &val))
		val = 1;
	/*
	 * Re-running the full boot sequence (PLL, FW image, CHI rings,
	 * datapath setup, calibration) after the firmware has already booted
	 * faults in the calibration loader (observed MIPS do_ade livelock even
	 * when the netdev is down). Require a full reboot once booted.
	 */
	mutex_lock(&priv->fw_boot_lock);
	if (priv->fw_ready || priv->fw_booted_once) {
		dev_err(dev,
			"fw_boot: refusing runtime re-boot while firmware has already booted; reboot the device instead\n");
		mutex_unlock(&priv->fw_boot_lock);
		return -EBUSY;
	}
	ret = wav500_boot_firmware(priv, val != 2);
	mutex_unlock(&priv->fw_boot_lock);
	return ret ? ret : count;
}

static ssize_t fw_boot_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct wav500_priv *priv = pci_get_drvdata(pdev);

	if (!READ_ONCE(priv->dp_inited)) {
		return sysfs_emit(buf,
			"ready=%d chi_magic=0x%08x irqs=%u rx_mgmt=%u tx_mgmt=%u rx_data=%u tx_data=%u\n",
			READ_ONCE(priv->fw_ready), priv->chi_magic_seen,
			priv->irq_count, priv->rx_mgmt_count,
			priv->tx_mgmt_count, priv->rx_data_count,
			priv->tx_data_count);
	}

	{
		struct wav500_dp_ring *r = &priv->bss_tx_ring;
		struct wav500_dp_ring *d = &priv->tx_ring;
		struct wav500_dp_ring *rx = &priv->rx_ring;
		struct wav500_dp_ring *brx = &priv->bss_rx_ring;
		struct wav500_vif *pvif = READ_ONCE(priv->primary_vif);
		u32 r_read = READ_ONCE(r->read_idx);
		u32 d_read = READ_ONCE(d->read_idx);
		u32 gh = r->get_hds_off ? wav500_r32(priv, r->get_hds_off) : 0;
		u32 own = (r->hds && r_read < r->count) ?
			(le32_to_cpu(r->hds[r_read].w[3]) >> 31) & 1U : 0;
		u32 dgh = d->get_hds_off ? wav500_r32(priv, d->get_hds_off) : 0;
		u32 rxgh = rx->get_hds_off ? wav500_r32(priv, rx->get_hds_off) : 0;
		u32 brxgh = brx->get_hds_off ? wav500_r32(priv, brx->get_hds_off) : 0;
		u32 irq_stat = wav500_r32(priv, WAV500_IRQ_STATUS);
		u32 dhead_own = (d->hds && d_read < d->count) ?
			(le32_to_cpu(d->hds[d_read].w[3]) >> 31) & 1U : 0;
		unsigned int d_own_count = 0;
		u32 di;

		if (d->hds)
			for (di = 0; di < d->count; di++)
				d_own_count +=
					(le32_to_cpu(d->hds[di].w[3]) >> 31) & 1U;

		return sysfs_emit(buf,
			"ready=%d chi_magic=0x%08x irqs=%u irq_stat=0x%x rx_mgmt=%u tx_mgmt=%u rx_data=%u tx_data=%u\n"
			"bss_tx: get_hds=%u w=%u r=%u inuse=%u/%u head_own=%u db=0x%x gh_off=0x%x ooo=%u unknown=%u\n"
			"data_tx: get_hds=%u w=%u r=%u inuse=%u/%u head_own=%u own_bm=%u qstop=%d done=%u\n"
			"rx: data_get_hds=%u bss_get_hds=%u\n",
			READ_ONCE(priv->fw_ready), priv->chi_magic_seen, priv->irq_count,
			irq_stat, priv->rx_mgmt_count, priv->tx_mgmt_count,
			priv->rx_data_count, priv->tx_data_count,
			gh, READ_ONCE(r->write_idx), r_read,
			bitmap_weight(r->in_use, r->count), r->count, own,
			r->doorbell_off, r->get_hds_off,
			READ_ONCE(priv->bss_ooo), READ_ONCE(priv->bss_unknown),
			dgh, READ_ONCE(d->write_idx), d_read,
			bitmap_weight(d->in_use, d->count), d->count, dhead_own,
			d_own_count,
			(pvif && pvif->ndev) ? netif_queue_stopped(pvif->ndev) : -1,
			priv->tx_done_count, rxgh, brxgh);
	}
}
static ssize_t test_ap_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct wav500_priv *priv = pci_get_drvdata(pdev);
	int mode = 0, ret;

	if (kstrtoint(buf, 0, &mode))
		mode = 0;
	wiphy_lock(priv->wiphy);
	mutex_lock(&priv->fw_boot_lock);
	ret = wav500_start_test_ap(priv, mode);
	mutex_unlock(&priv->fw_boot_lock);
	wiphy_unlock(priv->wiphy);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(test_ap);

static DEVICE_ATTR_RW(fw_boot);

static ssize_t coc_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));

	return sysfs_emit(buf, "%u\n", priv->coc_enabled ? 1 : 0);
}

static ssize_t coc_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;
	if (val && priv->ant_mask != 0x0f)	/* CoC tiers assume 4 chains */
		return -EOPNOTSUPP;
	ret = wav500_coc_set_enabled(priv, val);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(coc_enable);

static ssize_t coc_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));

	return sysfs_emit(buf, "enabled=%u ant=0x%02x/0x%02x pps=%u idle_s=%u\n",
			  priv->coc_enabled ? 1 : 0,
			  priv->cur_tx_ant, priv->cur_rx_ant,
			  priv->coc_last_pps, priv->coc_idle_ticks);
}
static DEVICE_ATTR_RO(coc_state);

static ssize_t temp_raw_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct wav500_priv *priv = pci_get_drvdata(to_pci_dev(dev));
	s32 t[3] = { 0, 0, 0 };
	int ret;

	ret = wav500_umi_get_temperature(priv, t);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d %d %d\n", t[0], t[1], t[2]);
}
static DEVICE_ATTR_RO(temp_raw);

static umode_t wav500_hwmon_is_visible(const void *drvdata,
				       enum hwmon_sensor_types type,
				       u32 attr, int channel)
{
	if (type == hwmon_temp && channel >= 0 && channel < 3 &&
	    (attr == hwmon_temp_input || attr == hwmon_temp_label))
		return 0444;
	return 0;
}

static int wav500_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct wav500_priv *priv = dev_get_drvdata(dev);
	s32 t[3] = { 0, 0, 0 };
	int ret;

	if (type != hwmon_temp || attr != hwmon_temp_input ||
	    channel < 0 || channel >= 3)
		return -EOPNOTSUPP;

	ret = wav500_umi_get_temperature(priv, t);
	if (ret)
		return ret;

	/* WAV500 UMI 0x042c returns temperature in degrees C */
	*val = (long)t[channel] * 1000L;
	return 0;
}

static int wav500_hwmon_read_string(struct device *dev,
				    enum hwmon_sensor_types type, u32 attr,
				    int channel, const char **str)
{
	static const char * const labels_5g[3] = {
		"WAV524 5GHz ch0", "WAV524 5GHz ch1", "WAV524 5GHz ch2"
	};
	static const char * const labels_2g[3] = {
		"WAV514 2.4GHz ch0", "WAV514 2.4GHz ch1", "WAV514 2.4GHz ch2"
	};
	struct wav500_priv *priv = dev_get_drvdata(dev);

	if (type != hwmon_temp || attr != hwmon_temp_label ||
	    channel < 0 || channel >= 3)
		return -EOPNOTSUPP;

	*str = priv->is_5ghz ? labels_5g[channel] : labels_2g[channel];
	return 0;
}

static const struct hwmon_channel_info * const wav500_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	NULL
};

static const struct hwmon_ops wav500_hwmon_ops = {
	.is_visible = wav500_hwmon_is_visible,
	.read = wav500_hwmon_read,
	.read_string = wav500_hwmon_read_string,
};

static const struct hwmon_chip_info wav500_hwmon_chip_info = {
	.ops = &wav500_hwmon_ops,
	.info = wav500_hwmon_info,
};

#define WAV500_THERMAL_MAX_STATE	3
#define WAV500_THERMAL_STEP_OFFSET	3	/* dB; the vendor uses 0, 3, 6, 9 */

static int wav500_cdev_get_max_state(struct thermal_cooling_device *cdev,
				     unsigned long *state)
{
	*state = WAV500_THERMAL_MAX_STATE;
	return 0;
}

static int wav500_cdev_get_cur_state(struct thermal_cooling_device *cdev,
				     unsigned long *state)
{
	struct wav500_priv *priv = cdev->devdata;

	*state = priv->tx_power_offset / WAV500_THERMAL_STEP_OFFSET;
	return 0;
}

static int wav500_cdev_set_cur_state(struct thermal_cooling_device *cdev,
				     unsigned long state)
{
	struct wav500_priv *priv = cdev->devdata;
	u8 offset;
	int ret = 0;

	if (state > WAV500_THERMAL_MAX_STATE)
		state = WAV500_THERMAL_MAX_STATE;
	offset = (u8)(state * WAV500_THERMAL_STEP_OFFSET);
	if (offset == priv->tx_power_offset)
		return 0;

	if (READ_ONCE(priv->fw_ready) && READ_ONCE(priv->radio_on))
		ret = wav500_umi_set_tx_power_offset(priv, offset);
	if (!ret || ret == -ENODATA) {
		WRITE_ONCE(priv->tx_power_offset, offset);
		ret = 0;
	}
	return ret;
}

static const struct thermal_cooling_device_ops wav500_cdev_ops = {
	.get_max_state = wav500_cdev_get_max_state,
	.get_cur_state = wav500_cdev_get_cur_state,
	.set_cur_state = wav500_cdev_set_cur_state,
};

static const struct thermal_trip wav500_thermal_trips[] = {
	{ .type = THERMAL_TRIP_PASSIVE, .temperature = 80000, .hysteresis = 5000 },
	{ .type = THERMAL_TRIP_PASSIVE, .temperature = 90000, .hysteresis = 5000 },
};

static int wav500_tz_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct wav500_priv *priv = thermal_zone_device_priv(tz);
	s32 t[3] = { 0, 0, 0 };
	int ret;

	if (!READ_ONCE(priv->fw_ready) || !READ_ONCE(priv->radio_on) ||
	    !READ_ONCE(priv->calibrated))
		return -EAGAIN;

	ret = wav500_umi_get_temperature(priv, t);
	/* "not now" must not count against the zone: with any other error the
	 * thermal core backs off and after some minutes disables the zone
	 */
	if (ret == -ENODATA)
		return -EAGAIN;
	if (ret)
		return ret;

	*temp = max3(t[0], t[1], t[2]) * 1000;
	return 0;
}

static bool wav500_tz_should_bind(struct thermal_zone_device *tz,
				  const struct thermal_trip *trip,
				  struct thermal_cooling_device *cdev,
				  struct cooling_spec *c)
{
	struct wav500_priv *priv = thermal_zone_device_priv(tz);

	if (cdev != priv->cdev)
		return false;
	c->lower = THERMAL_NO_LIMIT;
	c->upper = THERMAL_NO_LIMIT;
	c->weight = THERMAL_WEIGHT_DEFAULT;
	return true;
}

static const struct thermal_zone_device_ops wav500_tz_ops = {
	.get_temp = wav500_tz_get_temp,
	.should_bind = wav500_tz_should_bind,
};

static const struct thermal_zone_params wav500_tz_params = {
	.no_hwmon = true,
};

static int wav500_pci_probe(struct pci_dev *pdev,
			    const struct pci_device_id *id)
{
	struct wiphy *wiphy;
	struct wav500_priv *priv;
	u32 chip_raw, prog_ver;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	ret = pcim_iomap_regions(pdev, BIT(0), KBUILD_MODNAME);
	if (ret)
		return ret;

	pci_set_master(pdev);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	wiphy = wiphy_new(wav500_cfg_ops(), sizeof(*priv));
	if (!wiphy)
		return -ENOMEM;

	priv = wiphy_priv(wiphy);
	priv->pdev = pdev;
	priv->wiphy = wiphy;
	priv->bar0 = pcim_iomap_table(pdev)[0];
	priv->bar0_len = pci_resource_len(pdev, 0);
	priv->radio_idx = pci_domain_nr(pdev->bus) ? 1 : 0;
	priv->is_5ghz = (priv->radio_idx == domain_5g);
	ret = wav500_dc_choose(priv);
	if (ret) {
		wiphy_free(wiphy);
		return ret;
	}
	priv->ant_mask = (ant_mask & 0x0f) ?: 0x0f;
	spin_lock_init(&priv->ring_lock);
	spin_lock_init(&priv->ind_lock);
	spin_lock_init(&priv->irq_mask_lock);
	spin_lock_init(&priv->dp_lock);
	spin_lock_init(&priv->tx_lock);
	spin_lock_init(&priv->sta_lock);
#ifdef WAV500_DC
	spin_lock_init(&priv->sta_rx_lock);
#endif
	spin_lock_init(&priv->mgmt_log_lock);
	memset(priv->sta_by_sid, -1, sizeof(priv->sta_by_sid));
	mutex_init(&priv->fw_boot_lock);
	mutex_init(&priv->man_lock);
	priv->chg_jiffies = jiffies;
	init_completion(&priv->man_cfm);
	{
		int s;

		for (s = 0; s < WAV500_MAX_STAS; s++) {
			u64_stats_init(&priv->stas[s].rx_syncp);
			u64_stats_init(&priv->stas[s].tx_syncp);
		}
	}

	if (priv->bar0_len < WAV500_BAR0_MIN_LEN) {
		wiphy_free(wiphy);
		return -EINVAL;
	}

	chip_raw = wav500_r32(priv, WAV500_UMAC_CHIP_ID);
	priv->chip_id = chip_raw & 0xffff;
	prog_ver = wav500_r32(priv, WAV500_PROGMODEL_VER);

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (ret < 0) {
		dev_warn(&pdev->dev, "pci_alloc_irq_vectors failed: %d (falling back to pdev->irq=%d)\n",
			 ret, pdev->irq);
		priv->irq = pdev->irq;
	} else {
		priv->irq = pci_irq_vector(pdev, 0);
	}

	dev_info(&pdev->dev,
		 "WAV500 gen5b (%s) probed: BAR0=%pR chip_id=0x%04x (raw=0x%08x) prog_ver=0x%08x irq=%d (%s)\n",
		 priv->is_5ghz ? "5GHz" : "2.4GHz",
		 &pdev->resource[0], priv->chip_id, chip_raw, prog_ver,
		 priv->irq, pdev->msi_enabled ? "MSI" : "INTx");

	if (priv->irq > 0) {
		unsigned long irq_flags = pdev->msi_enabled ? 0 : IRQF_SHARED;

		ret = devm_request_irq(&pdev->dev, priv->irq, wav500_irq_handler,
				       irq_flags, KBUILD_MODNAME, priv);
		if (ret)
			dev_warn(&pdev->dev, "request_irq(%d) failed: %d\n",
				 priv->irq, ret);
		else
			priv->irq_requested = true;
	}

	set_wiphy_dev(wiphy, &pdev->dev);
	ret = wav500_cfg_init_wiphy(priv);
	if (ret) {
		if (priv->irq_requested) {
			devm_free_irq(&pdev->dev, priv->irq, priv);
			priv->irq_requested = false;
		}
		pci_free_irq_vectors(pdev);
		wiphy_free(wiphy);
		return ret;
	}

	wav500_stats_init(priv);
	ret = wiphy_register(wiphy);
	if (ret) {
		if (priv->irq_requested) {
			devm_free_irq(&pdev->dev, priv->irq, priv);
			priv->irq_requested = false;
		}
		pci_free_irq_vectors(pdev);
		wiphy_free(wiphy);
		return ret;
	}
	wav500_stats_debugfs(priv);

	ret = wav500_cfg_register_primary_vif(priv);
	if (ret) {
		if (priv->irq_requested) {
			devm_free_irq(&pdev->dev, priv->irq, priv);
			priv->irq_requested = false;
		}
		pci_free_irq_vectors(pdev);
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ret;
	}

	pci_set_drvdata(pdev, priv);
	wav500_dc_register_sysfs(priv);
	device_create_file(&pdev->dev, &dev_attr_fw_boot);
	device_create_file(&pdev->dev, &dev_attr_test_ap);
	device_create_file(&pdev->dev, &dev_attr_coc_enable);
	device_create_file(&pdev->dev, &dev_attr_coc_state);
	device_create_file(&pdev->dev, &dev_attr_temp_raw);
	if (wav500_cfg_client())
		device_create_file(&pdev->dev, &dev_attr_uplink);
	if (IS_REACHABLE(CONFIG_HWMON)) {
		struct device *hwmon_dev;

		hwmon_dev = !IS_REACHABLE(CONFIG_HWMON) ? NULL :
			hwmon_device_register_with_info(
			&pdev->dev,
			priv->is_5ghz ? "wav500_5g" : "wav500_2g",
			priv, &wav500_hwmon_chip_info, NULL);
		if (IS_ERR(hwmon_dev))
			dev_warn(&pdev->dev, "hwmon registration failed: %ld\n",
				 PTR_ERR(hwmon_dev));
		else
			priv->hwmon_dev = hwmon_dev;
	}
	if (IS_REACHABLE(CONFIG_THERMAL)) {
		const char *cdev_name = priv->is_5ghz ?
			"wav500-5g-txpwr" : "wav500-2g-txpwr";
		const char *tz_name = priv->is_5ghz ?
			"wav500-5g" : "wav500-2g";

		priv->cdev = thermal_cooling_device_register(cdev_name, priv,
							     &wav500_cdev_ops);
		if (IS_ERR(priv->cdev)) {
			dev_warn(&pdev->dev, "thermal cdev register failed: %ld\n",
				 PTR_ERR(priv->cdev));
			priv->cdev = NULL;
		}
		priv->tzd = thermal_zone_device_register_with_trips(
			tz_name, wav500_thermal_trips,
			ARRAY_SIZE(wav500_thermal_trips), priv,
			&wav500_tz_ops, &wav500_tz_params, 2000, 5000);
		if (IS_ERR(priv->tzd)) {
			dev_warn(&pdev->dev, "thermal zone register failed: %ld\n",
				 PTR_ERR(priv->tzd));
			priv->tzd = NULL;
		} else {
			thermal_zone_device_enable(priv->tzd);
		}
	}
	dev_info(&pdev->dev, "registered cfg80211 wiphy %s (trigger FW boot via sysfs fw_boot)\n",
		 wiphy_name(wiphy));
	if (!wav500_dc_of(priv))
		wav500_dc_umt_peer(priv);
	return 0;
}

static void wav500_pci_remove(struct pci_dev *pdev)
{
	struct wav500_priv *priv = pci_get_drvdata(pdev);

	if (!priv)
		return;
	if (IS_REACHABLE(CONFIG_HWMON) && priv->hwmon_dev) {
		hwmon_device_unregister(priv->hwmon_dev);
		priv->hwmon_dev = NULL;
	}
	if (priv->tzd) {
		thermal_zone_device_unregister(priv->tzd);
		priv->tzd = NULL;
	}
	if (priv->cdev) {
		thermal_cooling_device_unregister(priv->cdev);
		priv->cdev = NULL;
	}
	wav500_dc_umt_peer_gone(priv);
	wav500_dc_unregister_sysfs(priv);
	if (wav500_cfg_client())
		device_remove_file(&pdev->dev, &dev_attr_uplink);
	device_remove_file(&pdev->dev, &dev_attr_temp_raw);
	device_remove_file(&pdev->dev, &dev_attr_coc_state);
	device_remove_file(&pdev->dev, &dev_attr_coc_enable);
	device_remove_file(&pdev->dev, &dev_attr_test_ap);
	device_remove_file(&pdev->dev, &dev_attr_fw_boot);
	WRITE_ONCE(priv->radio_on, false);
	WRITE_ONCE(priv->test_ap_active, false);
	priv->dp_irq_enabled = false;
	wav500_irq_kill(priv);
	if (priv->irq_requested) {
		devm_free_irq(&pdev->dev, priv->irq, priv);
		priv->irq_requested = false;
	}
	pci_free_irq_vectors(pdev);
	WRITE_ONCE(priv->fw_ready, false);
	wav500_put_cpus_to_reset(priv);
	/* the DC timer looks at the netdevs and NAPI: stop it before they go */
	if (wav500_dc_of(priv))
		wav500_dc_stop(priv);
	wav500_dma_stop_watchdog(priv);
	wiphy_lock(priv->wiphy);
	wav500_coc_stop(priv);
	wiphy_unlock(priv->wiphy);
	wav500_cfg_unregister_primary_vif(priv);
	wiphy_unregister(priv->wiphy);
	wav500_dma_cleanup_rings(priv);
	if (priv->dp_rings_buf && !wav500_dc_keep(priv)) {
		dma_free_coherent(&pdev->dev, priv->dp_rings_len,
				  priv->dp_rings_buf, priv->dp_rings_dma);
		priv->dp_rings_buf = NULL;
	}
	if (priv->cal_buf)
		dma_free_coherent(&pdev->dev, priv->cal_alloc_len,
				  priv->cal_buf, priv->cal_dma);
	wiphy_free(priv->wiphy);
}

static const struct pci_device_id wav500_pci_ids[] = {
	{ PCI_DEVICE(WAV500_PCI_VENDOR_ID, WAV500_PCI_DEVICE_ID_GEN5B) },
	{ }
};
MODULE_DEVICE_TABLE(pci, wav500_pci_ids);

#ifdef WAV500_DC
static void wav500_pci_shutdown(struct pci_dev *pdev)
{
	struct wav500_priv *priv = pci_get_drvdata(pdev);

	if (priv && wav500_dc_of(priv))
		wav500_dc_quiesce(priv);
}
#endif

static struct pci_driver wav500_pci_driver = {
	.name = "wav500",
	.id_table = wav500_pci_ids,
	.probe = wav500_pci_probe,
	.remove = wav500_pci_remove,
#ifdef WAV500_DC
	.shutdown = wav500_pci_shutdown,
#endif
};
module_pci_driver(wav500_pci_driver);

MODULE_DESCRIPTION("Intel/Lantiq WAV500 (gen5b) cfg80211 Wi-Fi driver");
#ifdef WAV500_DC
/* MODULE_DESCRIPTION is stripped by this kernel and modpost then warns */
MODULE_INFO(description, "WAV500 Wi-Fi, DirectConnect stage 6-1/6-2 trial build");
#endif
MODULE_LICENSE("GPL");
