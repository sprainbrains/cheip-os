# MediaTek MT6631 FM radio driver (vendor GPLv2 source, ported to Linux 7.x)
obj-m := fmradio_drv.o
fmradio_drv-y := fm_module.o fm_main.o fm_config.o fm_rds_parser.o \
	fm_patch.o fm_utils.o fm_link.o fm_eint.o fm_cmd.o \
	mt6631_fm_lib.o mt6631_fm_rds.o
ccflags-y += -DMT6631_FM -I$(src)
