/* sd_card_spi.h
Copyright 2021 Carl John Kugler III

Licensed under the Apache License, Version 2.0 (the License); you may not use
this file except in compliance with the License. You may obtain a copy of the
License at

   http://www.apache.org/licenses/LICENSE-2.0
Unless required by applicable law or agreed to in writing, software distributed
under the License is distributed on an AS IS BASIS, WITHOUT WARRANTIES OR
CONDITIONS OF ANY KIND, either express or implied. See the License for the
specific language governing permissions and limitations under the License.
*/

#pragma once

#include "sd_card.h"

#ifdef __cplusplus
extern "C" {
#endif

void sd_spi_ctor(sd_card_t *sd_card_p);  // Constructor for sd_card_t

// Changed by SOS (lib/sdcard/SOS-CHANGES.md): how long a card may keep its caller waiting, over any
// number of calls. From sd_wait_budget(ms) on, the driver's waits end at once when no
// sd_wait_progress() came for `ms`, or when the waits that failed add up to `ms`. Whether one was
// ended so: sd_wait_spent(). sd_wait_budget(0) ends the limit. sd_wait_raise(ms) makes one that
// is set larger, and forgets nothing. One caller at a time.
void sd_wait_budget(uint32_t ms);
void sd_wait_raise(uint32_t ms);
void sd_wait_progress(void);
bool sd_wait_spent(void);
// And a limit for each turn of the caller's loop, for the calls made with no budget set. `ms`: the
// time since the watchdog was last fed, which sd_wait_unfed_hook() says, by which waits that fail
// are over, and the most they may add up to from one sd_wait_turn() to the next. While none has
// failed, each has its usual time; after one, those left get less, never under what a card that
// works may take (SD_WAIT_*_MS in sd_card_spi.c). sd_wait_turn_failed(): how long they took so far.
void sd_wait_turn(uint32_t ms);
uint32_t sd_wait_turn_failed(void);
// SD_WAIT_NO_LIMIT: the caller isn't under that watchdog (another core). The driver declares it
// weak: where nothing defines it, sd_wait_turn() limits nothing.
#define SD_WAIT_NO_LIMIT UINT32_MAX
uint32_t sd_wait_unfed_hook(void);
uint32_t sd_go_idle_state(sd_card_t *sd_card_p);

#ifdef __cplusplus
}
#endif
/* [] END OF FILE */
