#pragma once
// Build all kernels in the vendored tie728 s8 Conv/DW .S files.
// Arduino's prebuilt esp-dl ships empty stubs for these symbols.
#define DL_COMPILE_ALL 1
