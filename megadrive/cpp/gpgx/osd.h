/*
 * Platform glue for Genesis Plus GX in the Mega Drive 3D frontend.
 * Takes the place of the SDL port's osd.h.
 */

#ifndef _OSD_H_
#define _OSD_H_

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <stdlib.h>

#include "main.h"
#include "config.h"
#include "error.h"
#include "unzip.h"
#include "fileio.h"

/* The frontend copies its pad state into input.pad[] here, once per frame. */
#define osd_input_update vr_osd_input_update

/* Optional BIOS and lock-on images, looked for in the app's data folder. */
#define GG_ROM      vr_system_file("ggenie.bin")
#define AR_ROM      vr_system_file("areplay.bin")
#define SK_ROM      vr_system_file("sk.bin")
#define SK_UPMEM    vr_system_file("sk2chip.bin")
#define CD_BIOS_US  vr_system_file("bios_CD_U.bin")
#define CD_BIOS_EU  vr_system_file("bios_CD_E.bin")
#define CD_BIOS_JP  vr_system_file("bios_CD_J.bin")
#define MD_BIOS     vr_system_file("bios_MD.bin")
#define MS_BIOS_US  vr_system_file("bios_U.sms")
#define MS_BIOS_EU  vr_system_file("bios_E.sms")
#define MS_BIOS_JP  vr_system_file("bios_J.sms")
#define GG_BIOS     vr_system_file("bios.gg")

#endif /* _OSD_H_ */
