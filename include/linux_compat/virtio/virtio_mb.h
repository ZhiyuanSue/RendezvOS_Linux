#ifndef _LINUX_COMPAT_VIRTIO_MB_H_
#define _LINUX_COMPAT_VIRTIO_MB_H_

/*
 * Lightweight fences for virtqueue publisher / consumer ordering.
 * Device MMIO notify is separate (transport kick).
 */
#if defined(_X86_64_)
#include <arch/x86_64/sync/barrier.h>
#define virtio_mb()  mfence()
#define virtio_wmb() sfence()
#define virtio_rmb() lfence()
#elif defined(_AARCH64_)
#include <arch/aarch64/sync/barrier.h>
#define virtio_mb()  dmb(sy)
#define virtio_wmb() dmb(st)
#define virtio_rmb() dmb(ld)
#else
#define virtio_mb()  __asm__ __volatile__("" : : : "memory")
#define virtio_wmb() virtio_mb()
#define virtio_rmb() virtio_mb()
#endif

#endif
