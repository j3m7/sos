// A doorbell as the chip's: it rings until it is taken back. Here a timer's interrupt, which does so too.
#pragma once
#include "pico.h"
int multicore_doorbell_claim_unused(uint core_mask, bool required);
uint multicore_doorbell_irq_num(uint bell);
void multicore_doorbell_set_other_core(uint bell);
void multicore_doorbell_set_current_core(uint bell);
void multicore_doorbell_clear_other_core(uint bell);
void multicore_doorbell_clear_current_core(uint bell);
