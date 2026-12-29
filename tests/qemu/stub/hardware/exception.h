#pragma once
typedef void (*exception_handler_t)(void);
#define SVCALL_EXCEPTION (-5)
void exception_set_exclusive_handler(int num, exception_handler_t h);
exception_handler_t exception_get_vtable_handler(int num);
