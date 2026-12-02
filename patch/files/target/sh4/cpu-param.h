/*
 * SH4 cpu parameters for qemu.
 *
 * Copyright (c) 2005 Samuel Tardieu
 * SPDX-License-Identifier: LGPL-2.0-or-later
 */

#ifndef SH4_CPU_PARAM_H
#define SH4_CPU_PARAM_H

#define TARGET_LONG_BITS 32
#define TARGET_PAGE_BITS 12  /* 4k */
#define TARGET_PHYS_ADDR_SPACE_BITS  32
#ifdef CONFIG_USER_ONLY
# define TARGET_VIRT_ADDR_SPACE_BITS 31
#else
# define TARGET_VIRT_ADDR_SPACE_BITS 32
#endif

/*
 * hobicom (MTTCG): ゲストのメモリ順序は TSO 相当 (x86 と同じ。store→load の入れ替えだけ許す)。
 * Aquarius SH-2 は in-order・キャッシュは write-through だが、CPU 間の受け渡しは
 * 共有 RAM の CAS.L / TAS.B (完全な順序付け) でやる決まりなので、ここまで要求すれば足りる。
 * TCG_MO_ALL にすると x86 ホストで読みのたびに mfence が入って重くなる。
 */
#define TCG_GUEST_DEFAULT_MO      (TCG_MO_ALL & ~TCG_MO_ST_LD)

#endif
