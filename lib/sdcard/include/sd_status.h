/* sd_status.h
SPDX-License-Identifier: Apache-2.0

Added by SOS (lib/sdcard/SOS-CHANGES.md): the card's status bits, which the driver took from
FatFs's diskio.h until SOS deleted FatFs (docs/design/ext4.md §17, step 6). The names and values
are diskio.h's, so the driver's code is upstream's as it was. Under the library's LICENSE.
*/
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status of the card (sd_card_state_t's m_Status, and what init returns) */
typedef uint8_t DSTATUS;

/* Its bits */
#define STA_NOINIT 0x01 /* Not initialized */
#define STA_NODISK 0x02 /* No card in the socket */

#ifdef __cplusplus
}
#endif
