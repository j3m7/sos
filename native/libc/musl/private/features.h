// What musl's math files ask of its own <features.h>, for this library.
#ifndef FEATURES_H
#define FEATURES_H
#define hidden __attribute__((visibility("hidden")))
#define weak_alias(old, new) extern __typeof(old) new __attribute__((weak, alias(#old)))
#endif
