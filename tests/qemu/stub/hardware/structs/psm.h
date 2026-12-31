#pragma once
#include "pico.h"
typedef struct { volatile uint32_t wdsel; } fake_psm_t;
extern fake_psm_t fake_psm;
#define psm_hw (&fake_psm)
#define PSM_WDSEL_BITS      0x01ffffffu
#define PSM_WDSEL_ROSC_BITS 0x00000004u
#define PSM_WDSEL_XOSC_BITS 0x00000008u
