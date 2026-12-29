# SPDX-License-Identifier: GPL-2.0-only
# "make ... WAV500_DC=1" builds the module with DirectConnect
obj-m += wav500.o
wav500-y := wav500_pci.o wav500_ipc.o wav500_dma.o wav500_cfg.o wav500_sta.o
ifdef WAV500_DC
ccflags-y += -DWAV500_DC
wav500-y += wav500_dc.o wav500_dc_rx.o wav500_dc_umt.o wav500_dc_flow.o \
	wav500_dc_pae.o wav500_dc_l2.o
# traffic manager register offsets (private kernel header), as cbmprobe
CFLAGS_wav500_dc.o += -I$(srctree)/drivers/net/ethernet/lantiq/tmu
# DMA channel and packet MAC names of the two drivers the receive path uses
CFLAGS_wav500_dc_pae.o += -I$(srctree)/drivers/net/ethernet/lantiq/dma
CFLAGS_wav500_dc_pae.o += -I$(srctree)/drivers/net/dsa/lantiq
CFLAGS_wav500_dc_rx.o += -I$(srctree)/drivers/net/ethernet/lantiq/dma
CFLAGS_wav500_dc_rx.o += -I$(srctree)/drivers/net/dsa/lantiq
CFLAGS_wav500_dc_umt.o += -I$(srctree)/drivers/net/ethernet/lantiq/dma
CFLAGS_wav500_dc_umt.o += -I$(srctree)/drivers/net/dsa/lantiq
CFLAGS_wav500_dc_l2.o += -I$(srctree)/drivers/net/dsa/lantiq
endif
