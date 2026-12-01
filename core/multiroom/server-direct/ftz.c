/*
 * libftz: LD_PRELOAD that sets the VFP flush-to-zero bit (FPSCR.FZ) before main.
 *
 * The Pi Zero's ARM11 VFP cannot do arithmetic on denormal floats in hardware: each
 * such operation traps to the kernel and is emulated in software ("VFP bounce").
 * Audio decoding produces denormals in quiet passages and fades, so on some tracks
 * librespot's player thread spent ~46% of the CPU in the kernel and fell to ~0.45x
 * real time: long, repeating silences. Measured on the Zero, denormal maths costs
 * ~90x normal (0.75 s kernel vs 0.009 s); with FZ set it costs the same as normal.
 *
 * Denormals are below 1e-38, far under anything audible, so flushing them to zero
 * changes nothing you can hear. FPSCR is copied to new threads, so one constructor
 * covers librespot's player and decoder threads. A no-op on other architectures.
 */
__attribute__((constructor)) static void ftz(void) {
#if defined(__arm__) && defined(__VFP_FP__) && !defined(__SOFTFP__)
  unsigned int fpscr;
  __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
  fpscr |= (1u << 24); /* FZ: flush denormals to zero */
  __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr));
#endif
}
