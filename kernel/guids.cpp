/*
 * guids.cpp - Define PortCls, KS, and device-class GUIDs in one translation unit.
 */

#define PC_NEW_NAMES 1

#include <ntddk.h>
#include <initguid.h>
#include <wdmsec.h>
#include <portcls.h>
#include <ks.h>
#include <ksmedia.h>

// Custom device class GUID for IoCreateDeviceSecure (\Device\MoonRiver3Asio)
// {8D4F1B3A-43DA-49A1-9E2C-7B5A1D3F6E90}
DEFINE_GUID(GUID_DEVCLASS_MR3_ASIO_CTRL,
    0x8d4f1b3a, 0x43da, 0x49a1, 0x9e, 0x2c, 0x7b, 0x5a, 0x1d, 0x3f, 0x6e, 0x90);
