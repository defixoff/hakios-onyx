/*
 * The IOKit half of drivers/core/hakios.stubs.c: what the rest of the kernel calls in a driver that is left out of it,
 * for the calls that are C++ (docs/drivers-config.md).
 *
 * MiniIOSurfaceDrawn() now lives in iokit/Kernel/hakios.gpu.cpp (standard, built in all kernels) and returns true
 * whenever hakios_gpu_ready() is false.
 */
#include "MiniIOSurface.h"
