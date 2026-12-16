/* SPDX-License-Identifier: MPL-2.0 */
/* Stand-in for ps3recomp's include/ps3emu/log_first.h: true for the first `limit` uses of the counter `ctr`. */
#ifndef BRR_SHIM_LOG_FIRST_H
#define BRR_SHIM_LOG_FIRST_H
#define PS3_LOG_FIRST(ctr, limit) ((ctr) < (limit) && ++(ctr))
#endif
