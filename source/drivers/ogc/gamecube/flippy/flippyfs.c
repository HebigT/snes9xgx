/****************************************************************************
 * Snes9x GX - FlippyDrive file system
 *
 * flippyfs.c
 *
 * A newlib devoptab ("flippy:/") on top of the FlippyDrive file API from
 * Swiss (flippy.c). The FlippyDrive firmware owns the FAT/exFAT file system
 * on its microSD card and serves whole files over the disc drive connector,
 * so this is a file-level driver: there is no block device for libfat.
 *
 * Every transfer goes through a bounce buffer in main RAM. The disc drive
 * DMA writes to physical memory, and Snes9x GX keeps the ROM in ARAM-backed
 * virtual memory (see vm/vm.h), which DMA cannot reach.
 *
 * The FlippyDrive protocol code is not thread safe, so every call here holds
 * one mutex.
 ***************************************************************************/
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <ogc/dvd.h>
#include <ogc/mutex.h>

#include "flippy.h"
#include "flippyfs.h"

#define FLIPPYFS_NAME        "flippy"
#define FLIPPYFS_BOUNCE_SIZE (64 * 1024)

// rel_date values reported by DVD_Inquiry()
#define DRIVE_DATE_FLIPPY_BOOT  0x20220420 // FlippyDrive waiting for its boot command
#define DRIVE_DATE_FLIPPY_READY 0x20220426 // FlippyDrive ready for file commands

typedef struct
{
	flippyfileinfo * info; // 32-byte aligned: the drive DMAs into it
	u32  pos;
	bool write;
	bool append;
} flippyfs_file;

typedef struct
{
	flippydirinfo * info;  // 32-byte aligned: the drive DMAs into it
	char path[FLIPPY_MAX_PATH];
} flippyfs_dir;

static mutex_t fsMutex = LWP_MUTEX_NULL;
static bool mounted = false;
static u8 bounce[FLIPPYFS_BOUNCE_SIZE] ATTRIBUTE_ALIGN(32);

static void Lock(void)   { LWP_MutexLock(fsMutex); }
static void Unlock(void) { LWP_MutexUnlock(fsMutex); }

static int ResultToErrno(flippyresult res)
{
	switch(res)
	{
		case FLIPPY_RESULT_OK:                  return 0;
		case FLIPPY_RESULT_NO_FILE:
		case FLIPPY_RESULT_NO_PATH:             return ENOENT;
		case FLIPPY_RESULT_INVALID_NAME:
		case FLIPPY_RESULT_INVALID_PARAMETER:   return EINVAL;
		case FLIPPY_RESULT_DENIED:
		case FLIPPY_RESULT_LOCKED:              return EACCES;
		case FLIPPY_RESULT_EXIST:               return EEXIST;
		case FLIPPY_RESULT_WRITE_PROTECTED:     return EROFS;
		case FLIPPY_RESULT_INVALID_OBJECT:      return EBADF;
		case FLIPPY_RESULT_TOO_MANY_OPEN_FILES: return EMFILE;
		case FLIPPY_RESULT_NOT_ENOUGH_CORE:     return ENOMEM;
		case FLIPPY_RESULT_NOT_READY:
		case FLIPPY_RESULT_NOT_ENABLED:
		case FLIPPY_RESULT_NO_FILESYSTEM:       return ENODEV;
		default:                                return EIO;
	}
}

//! "flippy:/roms/game.smc" -> "/roms/game.smc". Trailing slashes are removed
//! (except for the root). Returns false if the result does not fit.
static bool ToDevicePath(const char * in, char out[FLIPPY_MAX_PATH])
{
	const char * p = strchr(in, ':');
	p = p ? p + 1 : in;

	size_t len;
	if(*p == '/')
		len = strlcpy(out, p, FLIPPY_MAX_PATH);
	else
	{
		out[0] = '/';
		len = strlcpy(out + 1, p, FLIPPY_MAX_PATH - 1) + 1;
	}

	if(len >= FLIPPY_MAX_PATH)
		return false;

	while(len > 1 && out[len - 1] == '/')
		out[--len] = '\0';

	return true;
}

static time_t FatToTime(u32 date, u32 time)
{
	if(date == 0)
		return 0;

	struct tm t;
	memset(&t, 0, sizeof(t));
	t.tm_year  = ((date >> 9) & 0x7F) + 80;
	t.tm_mon   = ((date >> 5) & 0x0F) - 1;
	t.tm_mday  = date & 0x1F;
	t.tm_hour  = (time >> 11) & 0x1F;
	t.tm_min   = (time >> 5) & 0x3F;
	t.tm_sec   = (time & 0x1F) * 2;
	t.tm_isdst = -1;
	return mktime(&t);
}

static void FillFileStat(struct stat * st, u64 size, bool isDir, time_t mtime)
{
	memset(st, 0, sizeof(struct stat));
	st->st_mode    = isDir ? (S_IFDIR | 0777) : (S_IFREG | 0666);
	st->st_nlink   = 1;
	st->st_size    = isDir ? 0 : (off_t)size;
	st->st_blksize = 512;
	st->st_blocks  = (st->st_size + 511) / 512;
	st->st_mtime   = mtime;
	st->st_atime   = mtime;
	st->st_ctime   = mtime;
}

/****************************************************************************
 * Files
 ***************************************************************************/
static int fs_open(struct _reent * r, void * fileStruct, const char * path, int flags, int mode)
{
	(void)mode;
	flippyfs_file * file = (flippyfs_file *)fileStruct;
	memset(file, 0, sizeof(flippyfs_file));

	char dp[FLIPPY_MAX_PATH];
	if(!ToDevicePath(path, dp))
	{
		r->_errno = ENAMETOOLONG;
		return -1;
	}

	flippyfileinfo * info = (flippyfileinfo *)memalign(32, sizeof(flippyfileinfo));
	if(!info)
	{
		r->_errno = ENOMEM;
		return -1;
	}

	bool write = (flags & O_ACCMODE) != O_RDONLY;
	flippyresult res;

	Lock();

	if(write)
	{
		// The firmware creates missing files when opened for writing, but has
		// no truncate, so work out O_CREAT/O_EXCL/O_TRUNC here first.
		res = flippy_open(info, dp, FLIPPY_FLAG_DEFAULT);

		if(res == FLIPPY_RESULT_OK)
		{
			flippy_close(info);

			if((flags & O_CREAT) && (flags & O_EXCL))
				res = FLIPPY_RESULT_EXIST;
			else if(flags & O_TRUNC)
				res = flippy_unlink(dp);
		}
		else if(res == FLIPPY_RESULT_NO_FILE && (flags & O_CREAT))
		{
			res = FLIPPY_RESULT_OK;
		}

		if(res == FLIPPY_RESULT_OK)
			res = flippy_open(info, dp, FLIPPY_FLAG_DEFAULT | FLIPPY_FLAG_WRITE);
	}
	else
	{
		res = flippy_open(info, dp, FLIPPY_FLAG_DEFAULT);
	}

	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		free(info);
		r->_errno = ResultToErrno(res);
		return -1;
	}

	if(info->file.size > 0xFFFFFFFFULL)
	{
		// The protocol's offsets are 32-bit
		Lock();
		flippy_close(info);
		Unlock();
		free(info);
		r->_errno = EFBIG;
		return -1;
	}

	file->info   = info;
	file->pos    = 0;
	file->write  = write;
	file->append = (flags & O_APPEND) != 0;
	return 0;
}

static int fs_close(struct _reent * r, void * fd)
{
	flippyfs_file * file = (flippyfs_file *)fd;

	if(!file || !file->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();
	flippyresult res = flippy_close(file->info);
	Unlock();

	free(file->info);
	file->info = NULL;

	if(res != FLIPPY_RESULT_OK && res != FLIPPY_RESULT_INVALID_OBJECT)
	{
		r->_errno = ResultToErrno(res);
		return -1;
	}
	return 0;
}

static ssize_t fs_read(struct _reent * r, void * fd, char * ptr, size_t len)
{
	flippyfs_file * file = (flippyfs_file *)fd;

	if(!file || !file->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();

	u32 size = (u32)file->info->file.size;

	if(file->pos >= size || len == 0)
	{
		Unlock();
		return 0;
	}

	if(len > size - file->pos)
		len = size - file->pos;

	size_t done = 0;

	while(done < len)
	{
		u32 chunk = len - done;
		if(chunk > FLIPPYFS_BOUNCE_SIZE)
			chunk = FLIPPYFS_BOUNCE_SIZE;

		flippyresult res = flippy_pread(file->info, bounce, chunk, file->pos);
		if(res != FLIPPY_RESULT_OK)
		{
			Unlock();
			if(done)
				return done;
			r->_errno = ResultToErrno(res);
			return -1;
		}

		memcpy(ptr + done, bounce, chunk);
		done += chunk;
		file->pos += chunk;
	}

	Unlock();
	return done;
}

static ssize_t fs_write(struct _reent * r, void * fd, const char * ptr, size_t len)
{
	flippyfs_file * file = (flippyfs_file *)fd;

	if(!file || !file->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	if(!file->write)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();

	if(file->append)
		file->pos = (u32)file->info->file.size;

	if((u64)file->pos + len > 0xFFFFFFFFULL)
	{
		Unlock();
		r->_errno = EFBIG;
		return -1;
	}

	size_t done = 0;

	while(done < len)
	{
		u32 chunk = len - done;
		if(chunk > FLIPPYFS_BOUNCE_SIZE)
			chunk = FLIPPYFS_BOUNCE_SIZE;

		memcpy(bounce, ptr + done, chunk);

		flippyresult res = flippy_pwrite(file->info, bounce, chunk, file->pos);
		if(res != FLIPPY_RESULT_OK)
		{
			Unlock();
			if(done)
				return done;
			r->_errno = ResultToErrno(res);
			return -1;
		}

		done += chunk;
		file->pos += chunk;

		// The write command doesn't report the new size, so track it here
		// (flippy_pread() refuses to read past the size it knows about)
		if(file->pos > file->info->file.size)
			file->info->file.size = file->pos;
	}

	Unlock();
	return done;
}

static off_t fs_seek(struct _reent * r, void * fd, off_t pos, int dir)
{
	flippyfs_file * file = (flippyfs_file *)fd;

	if(!file || !file->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();
	s64 base;
	switch(dir)
	{
		case SEEK_SET: base = 0; break;
		case SEEK_CUR: base = file->pos; break;
		case SEEK_END: base = (s64)file->info->file.size; break;
		default:
			Unlock();
			r->_errno = EINVAL;
			return -1;
	}

	s64 newPos = base + pos;
	if(newPos < 0 || newPos > 0xFFFFFFFFLL)
	{
		Unlock();
		r->_errno = EINVAL;
		return -1;
	}

	file->pos = (u32)newPos;
	Unlock();
	return (off_t)newPos;
}

static int fs_fstat(struct _reent * r, void * fd, struct stat * st)
{
	flippyfs_file * file = (flippyfs_file *)fd;

	if(!file || !file->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	FillFileStat(st, file->info->file.size, false, 0);
	return 0;
}

/****************************************************************************
 * Paths
 ***************************************************************************/
static int fs_stat(struct _reent * r, const char * path, struct stat * st)
{
	char dp[FLIPPY_MAX_PATH];
	if(!ToDevicePath(path, dp))
	{
		r->_errno = ENAMETOOLONG;
		return -1;
	}

	if(strcmp(dp, "/") == 0)
	{
		FillFileStat(st, 0, true, 0);
		return 0;
	}

	flippyfileinfo * info = (flippyfileinfo *)memalign(32, sizeof(flippyfileinfo));
	flippydirinfo * dinfo = (flippydirinfo *)memalign(32, sizeof(flippydirinfo));
	if(!info || !dinfo)
	{
		free(info);
		free(dinfo);
		r->_errno = ENOMEM;
		return -1;
	}

	int ret = 0;

	Lock();
	flippyresult res = flippy_open(info, dp, FLIPPY_FLAG_DEFAULT);
	if(res == FLIPPY_RESULT_OK)
	{
		FillFileStat(st, info->file.size, false, 0);
		flippy_close(info);
	}
	else
	{
		flippyresult dres = flippy_opendir(dinfo, dp);
		if(dres == FLIPPY_RESULT_OK)
		{
			FillFileStat(st, 0, true, 0);
			flippy_closedir(dinfo);
		}
		else
		{
			r->_errno = ResultToErrno(res);
			ret = -1;
		}
	}
	Unlock();

	free(info);
	free(dinfo);
	return ret;
}

static int fs_unlink(struct _reent * r, const char * path)
{
	char dp[FLIPPY_MAX_PATH];
	if(!ToDevicePath(path, dp))
	{
		r->_errno = ENAMETOOLONG;
		return -1;
	}

	Lock();
	flippyresult res = flippy_unlink(dp);
	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		r->_errno = ResultToErrno(res);
		return -1;
	}
	return 0;
}

static int fs_rename(struct _reent * r, const char * oldName, const char * newName)
{
	char oldPath[FLIPPY_MAX_PATH], newPath[FLIPPY_MAX_PATH];
	if(!ToDevicePath(oldName, oldPath) || !ToDevicePath(newName, newPath))
	{
		r->_errno = ENAMETOOLONG;
		return -1;
	}

	Lock();
	flippyresult res = flippy_rename(oldPath, newPath);
	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		r->_errno = ResultToErrno(res);
		return -1;
	}
	return 0;
}

static int fs_mkdir(struct _reent * r, const char * path, int mode)
{
	(void)mode;
	char dp[FLIPPY_MAX_PATH];
	if(!ToDevicePath(path, dp))
	{
		r->_errno = ENAMETOOLONG;
		return -1;
	}

	Lock();
	flippyresult res = flippy_mkdir(dp);
	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		r->_errno = ResultToErrno(res);
		return -1;
	}
	return 0;
}

/****************************************************************************
 * Directories
 ***************************************************************************/
static DIR_ITER * fs_diropen(struct _reent * r, DIR_ITER * dirState, const char * path)
{
	flippyfs_dir * dir = (flippyfs_dir *)dirState->dirStruct;
	memset(dir, 0, sizeof(flippyfs_dir));

	if(!ToDevicePath(path, dir->path))
	{
		r->_errno = ENAMETOOLONG;
		return NULL;
	}

	dir->info = (flippydirinfo *)memalign(32, sizeof(flippydirinfo));
	if(!dir->info)
	{
		r->_errno = ENOMEM;
		return NULL;
	}

	Lock();
	flippyresult res = flippy_opendir(dir->info, dir->path);
	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		free(dir->info);
		dir->info = NULL;
		r->_errno = ResultToErrno(res);
		return NULL;
	}

	return dirState;
}

static int fs_dirclose(struct _reent * r, DIR_ITER * dirState)
{
	flippyfs_dir * dir = (flippyfs_dir *)dirState->dirStruct;

	if(!dir || !dir->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();
	flippy_closedir(dir->info);
	Unlock();

	free(dir->info);
	dir->info = NULL;
	return 0;
}

static int fs_dirreset(struct _reent * r, DIR_ITER * dirState)
{
	flippyfs_dir * dir = (flippyfs_dir *)dirState->dirStruct;

	if(!dir || !dir->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	Lock();
	flippy_closedir(dir->info);
	flippyresult res = flippy_opendir(dir->info, dir->path);
	Unlock();

	if(res != FLIPPY_RESULT_OK)
	{
		r->_errno = ResultToErrno(res);
		return -1;
	}
	return 0;
}

static int fs_dirnext(struct _reent * r, DIR_ITER * dirState, char * filename, struct stat * filestat)
{
	flippyfs_dir * dir = (flippyfs_dir *)dirState->dirStruct;

	if(!dir || !dir->info)
	{
		r->_errno = EBADF;
		return -1;
	}

	flippyfilestat entry;
	flippyfilestat * result;

	Lock();
	for(;;)
	{
		flippyresult res = flippy_readdir(dir->info, &entry, &result);

		if(res != FLIPPY_RESULT_OK || result == NULL)
		{
			Unlock();
			r->_errno = ENOENT; // end of directory
			return -1;
		}

		if(strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0 || strcmp(entry.name, "?") == 0)
			continue;

		break;
	}
	Unlock();

	entry.name[FLIPPY_MAX_PATH - 1] = '\0';
	strlcpy(filename, entry.name, NAME_MAX + 1);

	if(filestat)
		FillFileStat(filestat, entry.size, entry.type == FLIPPY_TYPE_DIR, FatToTime(entry.date, entry.time));

	return 0;
}

/****************************************************************************
 * Device
 ***************************************************************************/
static const devoptab_t flippyDevoptab =
{
	.name         = FLIPPYFS_NAME,
	.structSize   = sizeof(flippyfs_file),
	.open_r       = fs_open,
	.close_r      = fs_close,
	.write_r      = fs_write,
	.read_r       = fs_read,
	.seek_r       = fs_seek,
	.fstat_r      = fs_fstat,
	.stat_r       = fs_stat,
	.unlink_r     = fs_unlink,
	.rename_r     = fs_rename,
	.mkdir_r      = fs_mkdir,
	.dirStateSize = sizeof(flippyfs_dir),
	.diropen_r    = fs_diropen,
	.dirreset_r   = fs_dirreset,
	.dirnext_r    = fs_dirnext,
	.dirclose_r   = fs_dirclose,
	.rmdir_r      = fs_unlink, // the firmware's unlink also removes empty folders
	.lstat_r      = fs_stat,
};

//! Gets the FlippyDrive into the "ready" state the way Swiss does:
//!  - passthrough (bypass) mode answers with the real drive's date: leave it
//!  - a FlippyDrive still in its boot state needs its boot command
static flippyresult WakeFlippy(void)
{
	static dvddrvinfo driveInfo ATTRIBUTE_ALIGN(32);
	dvdcmdblk block;

	if(DVD_Inquiry(&block, &driveInfo) < 0)
		return FLIPPY_RESULT_NOT_READY;

	switch(driveInfo.rel_date)
	{
		case 0x20010608:
		case 0x20010831:
		case 0x20020402:
		case 0x20020823:
			// A real drive's date: either no FlippyDrive, or one in passthrough
			// mode. Swiss sends the same "leave passthrough" command here.
			if(flippy_bypass(false) != FLIPPY_RESULT_OK)
				return FLIPPY_RESULT_NOT_READY;
			if(DVD_Inquiry(&block, &driveInfo) < 0)
				return FLIPPY_RESULT_NOT_READY;
			if(driveInfo.rel_date != DRIVE_DATE_FLIPPY_BOOT)
				break;
			// fall through
		case DRIVE_DATE_FLIPPY_BOOT:
			if(flippy_boot(FLIPPY_MODE_BOOT) != FLIPPY_RESULT_OK ||
			   flippy_boot(FLIPPY_MODE_NOUPDATE) != FLIPPY_RESULT_OK)
				return FLIPPY_RESULT_NOT_READY;

			for(int i = 0; i < 100 && driveInfo.rel_date != DRIVE_DATE_FLIPPY_READY; i++) // ~10 s
			{
				usleep(100 * 1000);
				if(DVD_Inquiry(&block, &driveInfo) < 0)
					return FLIPPY_RESULT_NOT_READY;
			}
			break;
		default:
			break;
	}

	return driveInfo.rel_date == DRIVE_DATE_FLIPPY_READY ? FLIPPY_RESULT_OK : FLIPPY_RESULT_NOT_READY;
}

flippyfs_result flippyfs_mount(void)
{
	if(fsMutex == LWP_MUTEX_NULL)
		LWP_MutexInit(&fsMutex, false);

	if(mounted)
		return FLIPPYFS_OK;

	Lock();
	flippyresult res = flippy_init();

	if(res == FLIPPY_RESULT_NOT_READY && WakeFlippy() == FLIPPY_RESULT_OK)
		res = flippy_init();
	Unlock();

	if(res == FLIPPY_RESULT_INT_ERR)
		return FLIPPYFS_OLD_FIRMWARE;
	if(res != FLIPPY_RESULT_OK)
		return FLIPPYFS_NOT_FOUND;

	if(AddDevice(&flippyDevoptab) < 0)
		return FLIPPYFS_FAILED;

	mounted = true;
	return FLIPPYFS_OK;
}

void flippyfs_unmount(void)
{
	if(!mounted)
		return;

	RemoveDevice(FLIPPYFS_NAME ":");
	mounted = false;

	Lock();
	flippy_close_range(1, FLIPPY_MAX_HANDLES + 1);
	Unlock();
}

bool flippyfs_is_mounted(void)
{
	return mounted;
}
