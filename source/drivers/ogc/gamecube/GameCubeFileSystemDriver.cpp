/****************************************************************************
 * Platform Abstraction Layer (OGC driver)
 * Daryl Borth 2026
 * GameCubeFileSystemDriver.cpp
 *
 * GameCube storage device enumeration + mounting: SD Gecko slots A/B,
 * SD2SP2 (port2), GC Loader, FlippyDrive, and DVD. Slots A/B and port2 are
 * polled for hotplug via a real EXI presence probe; GC Loader, FlippyDrive
 * and DVD are not
 ***************************************************************************/
#include <stdio.h>
#include <string.h>
#include <sdcard/gcsd.h>
#include <ogc/dvd.h>

#include "GameCubeFileSystemDriver.h"
#include "flippy/flippyfs.h"

#define FLIPPY_PREFIX "flippy:/"

static DISC_INTERFACE * GetDiscSlotA()    { return get_io_gcsda(); }
static DISC_INTERFACE * GetDiscSlotB()    { return get_io_gcsdb(); }
static DISC_INTERFACE * GetDiscPort2()    { return get_io_gcsd2(); }
static DISC_INTERFACE * GetDiscGcLoader() { return &__io_gcode; }

// autoMountAtStartup: true for carda/cardb/port2 - all three go through
// the same cheap, safe EXI presence probe. GC Loader is startup-only
// (pollable=false) - see the descriptor field comment.
static const OgcFatSlotDescriptor gameCubeFatSlots[] =
{
	{ DEVICE_SD_SLOTA,    GetDiscSlotA,    "carda",    "carda:/",    "SD Gecko Slot A", "SD card not found!", false, true,  true  },
	{ DEVICE_SD_SLOTB,    GetDiscSlotB,    "cardb",    "cardb:/",    "SD Gecko Slot B", "SD card not found!", false, true,  true  },
	{ DEVICE_SD_PORT2,    GetDiscPort2,    "port2",    "port2:/",    "SD in SP2",       "SD card not found!", false, true,  true  },
	{ DEVICE_SD_GCLOADER, GetDiscGcLoader, "gcloader", "gcloader:/", "GC Loader",       "SD card not found!", false, false, false },
};

void GameCubeFileSystemDriver::init()
{
	DVD_Init();

	fatSlots     = gameCubeFatSlots;
	fatSlotCount = sizeof(gameCubeFatSlots) / sizeof(gameCubeFatSlots[0]);
	dvdDisc      = &__io_gcdvd;
	unsupportedFormatMessage = "Unsupported format - please use FAT32/exFAT.";

	smbDriver.init();

	initFatSlotsAndAutoMount(); // also auto-mounts the FlippyDrive - see enumerateStorageDevices()
}

const int * GameCubeFileSystemDriver::getValidLoadDevices(int & outCount) const
{
	static const int devices[] = { DEVICE_AUTO, DEVICE_SD_SLOTA, DEVICE_SD_SLOTB, DEVICE_SD_PORT2, DEVICE_SD_FLIPPY, DEVICE_SD_GCLOADER, DEVICE_DVD, DEVICE_SMB };
	outCount = sizeof(devices) / sizeof(devices[0]);
	return devices;
}

const int * GameCubeFileSystemDriver::getValidSaveDevices(int & outCount) const
{
	static const int devices[] = { DEVICE_AUTO, DEVICE_SD_SLOTA, DEVICE_SD_SLOTB, DEVICE_SD_PORT2, DEVICE_SD_FLIPPY, DEVICE_SD_GCLOADER, DEVICE_SMB };
	outCount = sizeof(devices) / sizeof(devices[0]);
	return devices;
}

/****************************************************************************
 * FlippyDrive
 *
 * The FlippyDrive sits on the disc drive connector and serves files from its
 * microSD card over FlippyDrive-specific disc commands (see flippy/), so it
 * gets its own devoptab ("flippy:/") instead of a libfat mount.
 ***************************************************************************/
int GameCubeFileSystemDriver::enumerateStorageDevices(StorageDevice outDevices[MAX_STORAGE_DEVICES])
{
	int count = OgcFileSystemDriver::enumerateStorageDevices(outDevices);

	if(count >= MAX_STORAGE_DEVICES)
		return count;

	// List it just before DVD/SMB, which the base always appends last
	int insertAt = count;
	for(int i = 0; i < count; i++)
	{
		if(outDevices[i].id == DEVICE_DVD)
		{
			insertAt = i;
			break;
		}
	}

	for(int i = count; i > insertAt; i--)
		outDevices[i] = outDevices[i - 1];

	StorageDevice & flippy = outDevices[insertAt];
	flippy.id = DEVICE_SD_FLIPPY;
	snprintf(flippy.prefix, sizeof(flippy.prefix), "%s", FLIPPY_PREFIX);
	snprintf(flippy.name, sizeof(flippy.name), "%s", "FlippyDrive");
	flippy.volumeLabel[0] = '\0';
	flippy.removable = false;
	flippy.autoMountAtStartup = true; // the probe is one drive inquiry
	flippy.alwaysListed = false;      // shown once mounted - see isDevicePresent()

	return count + 1;
}

MountResult GameCubeFileSystemDriver::mountFlippy()
{
	if(unmountRequired[DEVICE_SD_FLIPPY])
	{
		unmountRequired[DEVICE_SD_FLIPPY] = false;
		flippyfs_unmount();
		isMounted[DEVICE_SD_FLIPPY] = false;
	}

	if(isMounted[DEVICE_SD_FLIPPY])
		return MountResult::Success;

	if(flippyAbsent)
		return MountResult::DeviceNotFound;

	flippyfs_result result = flippyfs_mount();
	flippyOldFirmware = (result == FLIPPYFS_OLD_FIRMWARE);

	switch(result)
	{
		case FLIPPYFS_OK:
			isMounted[DEVICE_SD_FLIPPY] = true;
			isPresentCache[DEVICE_SD_FLIPPY] = true;
			return MountResult::Success;

		case FLIPPYFS_NOT_FOUND:
			flippyAbsent = true;
			isPresentCache[DEVICE_SD_FLIPPY] = false;
			return MountResult::DeviceNotFound;

		default:
			isPresentCache[DEVICE_SD_FLIPPY] = true;
			return MountResult::MountFailed;
	}
}

MountResult GameCubeFileSystemDriver::mountStorageDevice(int deviceId)
{
	if(deviceId == DEVICE_SD_FLIPPY)
		return mountFlippy();

	// The FlippyDrive answers every disc command, so a data DVD can't be read
	// through the real drive while it is in use
	if(deviceId == DEVICE_DVD && isMounted[DEVICE_SD_FLIPPY])
		return MountResult::DeviceNotFound;

	return OgcFileSystemDriver::mountStorageDevice(deviceId);
}

const char * GameCubeFileSystemDriver::mountResultMessage(int deviceId, MountResult result)
{
	if(deviceId == DEVICE_SD_FLIPPY)
	{
		if(flippyOldFirmware)
			return "FlippyDrive firmware is too old - please update it.";
		return result == MountResult::MountFailed ? "FlippyDrive could not be opened." : "FlippyDrive not found!";
	}

	if(deviceId == DEVICE_DVD && isMounted[DEVICE_SD_FLIPPY])
		return "DVD is unavailable while the FlippyDrive is in use.";

	return OgcFileSystemDriver::mountResultMessage(deviceId, result);
}

void GameCubeFileSystemDriver::invalidateStorageDevice(int deviceId)
{
	if(deviceId == DEVICE_SD_FLIPPY)
	{
		isMounted[DEVICE_SD_FLIPPY] = false;
		unmountRequired[DEVICE_SD_FLIPPY] = true;
		flippyAbsent = false; // allow a fresh probe
		return;
	}

	OgcFileSystemDriver::invalidateStorageDevice(deviceId);
}

bool GameCubeFileSystemDriver::isDevicePresent(int deviceId) const
{
	if(deviceId == DEVICE_SD_FLIPPY)
		return isMounted[DEVICE_SD_FLIPPY];

	return OgcFileSystemDriver::isDevicePresent(deviceId);
}

const char * GameCubeFileSystemDriver::getDevicePrefix(int device) const
{
	if(device == DEVICE_SD_FLIPPY)
		return FLIPPY_PREFIX;

	return OgcFileSystemDriver::getDevicePrefix(device);
}

const char * GameCubeFileSystemDriver::getMountPath(int device) const
{
	if(device == DEVICE_SD_FLIPPY)
		return isMounted[DEVICE_SD_FLIPPY] ? FLIPPY_PREFIX : "";

	return OgcFileSystemDriver::getMountPath(device);
}

void GameCubeFileSystemDriver::shutdownPlatform()
{
	// Close every handle so the FlippyDrive is clean for whatever runs next
	flippyfs_unmount();
	isMounted[DEVICE_SD_FLIPPY] = false;
}
