/*
 * Odds and ends a Genesis Plus GX port has to provide.  The NTSC filter is
 * never turned on here, but the renderer refers to its state regardless.
 */

#include "shared.h"
#include "md_ntsc.h"
#include "sms_ntsc.h"

md_ntsc_t *md_ntsc;
sms_ntsc_t *sms_ntsc;
