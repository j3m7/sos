#pragma once
#include "pico.h"
void irq_set_exclusive_handler(uint num, void (*h)(void));
void irq_set_enabled(uint num, bool on);
