/*
 * Minimal fallback shim when libobs headers include <simde/x86/sse2.h> on x86_64
 * without the external simde package installed.
 */
#ifndef OBS_VKINTEROP_COMPAT_SIMDE_SSE2_H
#define OBS_VKINTEROP_COMPAT_SIMDE_SSE2_H

#if defined(__x86_64__) || defined(__i386__)
#include <emmintrin.h>
#else
#error "simde headers are required on non-x86 architectures"
#endif

#endif
