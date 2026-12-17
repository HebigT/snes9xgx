/****************************************************************************
 * Platform Abstraction Layer (OGC driver)
 * Daryl Borth 2026
 * GameCubeFileSystemDriver.h
 ***************************************************************************/
#pragma once
#include "../OgcFileSystemDriver.h"

//!GameCube FileSystemDriver: memory card slots, GC Loader, FlippyDrive and
//!DVD, plus DEVICE_SMB (broadband adapter). Enumeration/mount/poll logic
//!for the FAT slots lives in the shared OgcFileSystemDriver base; the
//!FlippyDrive is a file-level device (no libfat), handled here.
class GameCubeFileSystemDriver : public OgcFileSystemDriver
{
	public:
		void init() override;

		const int * getValidLoadDevices(int & outCount) const override;
		const int * getValidSaveDevices(int & outCount) const override;

		int enumerateStorageDevices(StorageDevice outDevices[MAX_STORAGE_DEVICES]) override;
		MountResult mountStorageDevice(int deviceId) override;
		const char * mountResultMessage(int deviceId, MountResult result) override;
		void invalidateStorageDevice(int deviceId) override;
		bool isDevicePresent(int deviceId) const override;
		const char * getDevicePrefix(int device) const override;
		const char * getMountPath(int device) const override;

	protected:
		void shutdownPlatform() override;

	private:
		MountResult mountFlippy();

		bool flippyAbsent = false;      //!< probed once and nothing answered - don't reset the drive again
		bool flippyOldFirmware = false; //!< a FlippyDrive answered, but its firmware is too old
};
