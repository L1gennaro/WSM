#!/usr/bin/env python3
"""Apply the Windows exact-PnP-instance selector to the pinned Reims QEMU tree."""
from pathlib import Path
import sys

if len(sys.argv) != 2:
    raise SystemExit("usage: patch-qemu-iphone-usb.py <qemu-source-root>")

root = Path(sys.argv[1]).resolve()
source_path = root / "hw" / "usb" / "host-libusb.c"
header_path = root / "hw" / "usb" / "host-instance-id.h"
if not source_path.is_file():
    raise SystemExit(f"QEMU source file not found: {source_path}")

source = source_path.read_text(encoding="utf-8")
marker = '#include "host-instance-id.h"'
if marker in source:
    if not header_path.is_file() or "reims_libusb_get_windows_instance_id" not in header_path.read_text(encoding="utf-8"):
        raise SystemExit("QEMU instance-ID patch is only partially present")
    print("QEMU iPhone USB instance-ID patch already applied")
    raise SystemExit(0)

def replace_once(old: str, new: str, label: str) -> None:
    global source
    count = source.count(old)
    if count != 1:
        raise SystemExit(f"{label}: expected exactly one anchor, found {count}")
    source = source.replace(old, new, 1)

replace_once(
    "#include <libusb.h>\n",
    '#include <libusb.h>\n#include "host-instance-id.h"\n',
    "include"
)

replace_once(
    "    char                             *hostdevice;\n",
    "    char                             *hostdevice;\n"
    "#ifdef CONFIG_WIN32\n"
    "    char                             *host_instance_id;\n"
    "    USBHostInstanceIdRead             instance_id_read;\n"
    "#endif\n",
    "USBHostDevice fields"
)

check_function = r'''
#ifdef CONFIG_WIN32
static int usb_host_check_instance_id(USBHostDevice *s, libusb_device *dev)
{
    int rc = usb_host_instance_id_match(dev, s->host_instance_id,
                                        s->instance_id_read);

    if (rc != 0 && rc != LIBUSB_ERROR_NOT_FOUND) {
        warn_report_once("usb-host instance ID lookup refused: %s",
                         libusb_strerror(rc));
    }
    return rc;
}
#endif

'''
replace_once(
    "static int usb_host_open(USBHostDevice *s, libusb_device *dev, int hostfd)\n",
    check_function + "static int usb_host_open(USBHostDevice *s, libusb_device *dev, int hostfd)\n",
    "instance-ID matcher"
)

replace_once(
    "    if (s->dh != NULL) {\n"
    "        goto fail;\n"
    "    }\n\n"
    "    if (dev) {\n",
    "    if (s->dh != NULL) {\n"
    "        goto fail;\n"
    "    }\n"
    "#ifdef CONFIG_WIN32\n"
    "    if (usb_host_check_instance_id(s, dev) != 0) {\n"
    "        return -1;\n"
    "    }\n"
    "#endif\n\n"
    "    if (dev) {\n",
    "usb_host_open identity guard"
)

replace_once(
    "static void usb_host_realize(USBDevice *udev, Error **errp)\n"
    "{\n"
    "    USBHostDevice *s = USB_HOST_DEVICE(udev);\n"
    "    libusb_device *ldev;\n"
    "    int rc;\n\n"
    "    if (usb_host_init() != 0) {\n",
    "static void usb_host_realize(USBDevice *udev, Error **errp)\n"
    "{\n"
    "    USBHostDevice *s = USB_HOST_DEVICE(udev);\n"
    "    libusb_device *ldev;\n"
    "    int rc;\n\n"
    "#ifdef CONFIG_WIN32\n"
    "    if (s->host_instance_id) {\n"
    "        if (!usb_host_instance_id_valid(s->host_instance_id)) {\n"
    "            error_setg(errp, \"host-instance-id must be an exact PnP instance ID\");\n"
    "            return;\n"
    "        }\n"
    "        if (s->hostdevice) {\n"
    "            error_setg(errp, \"host-instance-id cannot be used with hostdevice\");\n"
    "            return;\n"
    "        }\n"
    "        s->instance_id_read = usb_host_instance_id_resolve(libusb_get_version());\n"
    "        if (!s->instance_id_read) {\n"
    "            error_setg(errp, \"host-instance-id requires the Reims libusb instance-ID extension; update the engine\");\n"
    "            return;\n"
    "        }\n"
    "    }\n"
    "#endif\n\n"
    "    if (usb_host_init() != 0) {\n",
    "usb_host_realize validation"
)

replace_once(
    "                if (f->product_id > 0 &&\n"
    "                    f->product_id != ddesc.idProduct) {\n"
    "                    continue;\n"
    "                }\n\n"
    "                /* We got a match */\n",
    "                if (f->product_id > 0 &&\n"
    "                    f->product_id != ddesc.idProduct) {\n"
    "                    continue;\n"
    "                }\n"
    "#ifdef CONFIG_WIN32\n"
    "                if (usb_host_check_instance_id(s, devs[i]) != 0) {\n"
    "                    continue;\n"
    "                }\n"
    "#endif\n\n"
    "                /* We got a match */\n",
    "auto-scan exact identity filter"
)

replace_once(
    "    (void)libusb_set_option(ctx, LIBUSB_OPTION_USE_USBDK);\n",
    "    /* The exact Windows PnP identity extension requires the native backend; UsbDk cannot expose it. */\n",
    "native Windows backend for exact PnP identity"
)

replace_once(
    "    DEFINE_PROP_UINT32(\"productid\", USBHostDevice, match.product_id, 0),\n",
    "    DEFINE_PROP_UINT32(\"productid\", USBHostDevice, match.product_id, 0),\n"
    "#ifdef CONFIG_WIN32\n"
    "    DEFINE_PROP_STRING(\"host-instance-id\", USBHostDevice, host_instance_id),\n"
    "#endif\n",
    "host-instance-id property"
)

header = r'''/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_USB_HOST_INSTANCE_ID_H
#define HW_USB_HOST_INSTANCE_ID_H

#include <glib.h>
#include <libusb.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define USB_HOST_INSTANCE_ID_SIZE 800

typedef int (LIBUSB_CALL *USBHostInstanceIdRead)(libusb_device *, char *, int);

#ifdef _WIN32
static inline USBHostInstanceIdRead usb_host_instance_id_resolve(
    const struct libusb_version *version)
{
    HMODULE module;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)version, &module)) {
        return NULL;
    }
    return (USBHostInstanceIdRead)GetProcAddress(
        module, "reims_libusb_get_windows_instance_id");
}
#endif

static inline bool usb_host_instance_id_valid(const char *id)
{
    const char *p, *part;
    unsigned int separators = 0;

    if (!id || strnlen(id, USB_HOST_INSTANCE_ID_SIZE) ==
        USB_HOST_INSTANCE_ID_SIZE || !g_utf8_validate(id, -1, NULL) ||
        g_utf8_strlen(id, -1) >= 200) {
        return false;
    }
    part = id;
    for (p = id; *p; p++) {
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p == 0x7f ||
            *p == '/' || *p == '*' || *p == '?') {
            return false;
        }
        if (*p == '\\') {
            if (p == part || ++separators > 2) {
                return false;
            }
            part = p + 1;
        }
    }
    return separators == 2 && p != part;
}

static inline int usb_host_instance_id_match(libusb_device *dev,
                                             const char *expected,
                                             USBHostInstanceIdRead read_id)
{
    char actual[USB_HOST_INSTANCE_ID_SIZE];
    int rc;

    if (!expected) {
        return 0;
    }
    if (!usb_host_instance_id_valid(expected)) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (!read_id) {
        return LIBUSB_ERROR_NOT_SUPPORTED;
    }
    memset(actual, 0xff, sizeof(actual));
    rc = read_id(dev, actual, sizeof(actual));
    if (rc != 0) {
        return rc < 0 ? rc : LIBUSB_ERROR_IO;
    }
    if (!memchr(actual, 0, sizeof(actual)) ||
        !usb_host_instance_id_valid(actual)) {
        return LIBUSB_ERROR_IO;
    }
    return strcmp(expected, actual) == 0 ? 0 : LIBUSB_ERROR_NOT_FOUND;
}

#endif
'''
if header_path.exists():
    raise SystemExit(f"refusing to overwrite existing QEMU header: {header_path}")
header_path.write_text(header, encoding="utf-8", newline="\n")
source_path.write_text(source, encoding="utf-8", newline="\n")
print("Applied QEMU usb-host host-instance-id property and exact PnP matcher")
