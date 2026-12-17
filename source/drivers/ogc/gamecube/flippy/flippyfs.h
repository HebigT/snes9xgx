/****************************************************************************
 * Snes9x GX - FlippyDrive file system
 *
 * flippyfs.h
 *
 * Exposes the FlippyDrive's microSD card as a newlib devoptab ("flippy:/"),
 * so ordinary fopen()/opendir()/stat() calls reach files on the FlippyDrive.
 * The FlippyDrive protocol itself (flippy.c/flippy.h) is taken from Swiss.
 ***************************************************************************/
#ifndef _FLIPPYFS_H_
#define _FLIPPYFS_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
	FLIPPYFS_OK = 0,
	FLIPPYFS_NOT_FOUND,     //!< no FlippyDrive answered on the disc drive connector
	FLIPPYFS_OLD_FIRMWARE,  //!< a FlippyDrive is present but its firmware is too old
	FLIPPYFS_FAILED         //!< detected, but the device could not be registered
} flippyfs_result;

//! Detects the FlippyDrive and registers the "flippy:" device.
//! Safe to call on a console without a FlippyDrive (returns FLIPPYFS_NOT_FOUND).
flippyfs_result flippyfs_mount(void);

//! Unregisters "flippy:" and closes every file handle this program opened.
void flippyfs_unmount(void);

//! true while "flippy:" is registered
bool flippyfs_is_mounted(void);

#ifdef __cplusplus
}
#endif

#endif
