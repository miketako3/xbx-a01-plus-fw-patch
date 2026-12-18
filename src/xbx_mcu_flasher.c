/*
 * xbx_mcu_flasher.c — macOS IOKit HID MCU flasher & recovery tool for XREAL xbx a01+ (helen_pro / P1012010)
 *
 * Implements the Helen MCU USB HID OTA protocol:
 *   - VID 0x3318, Kernel PID 0x0442 (1090), Boot PID 0x0441 (1089)
 *   - 64-byte HID Output/Input reports, Report ID 0, 0xFD framing, IEEE CRC-32 (0xEDB88320)
 *   - Kernel (0x0442): JUMP-PREPARE (62) -> JUMP (68) -> wait for Boot (0x0441)
 *   - Boot   (0x0441): MCU-START (63, header 64B in 42B+22B) -> MCU-TRANSMIT (64, 42B chunks)
 *                      -> MCU-FINISH (65) -> JUMP (66) -> wait for Kernel (0x0442)
 *   - Supports resuming/restoring directly if the device is already in Boot mode (0x0441).
 *
 * Usage:
 *   ./build/xbx_mcu_flasher --probe
 *   ./build/xbx_mcu_flasher --dry-run <fw.bin>
 *   ./build/xbx_mcu_flasher --flash <fw.bin>
 *   ./build/xbx_mcu_flasher --restore [stock_mcu.bin]   (default: fw/mcu_stock.bin)
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define XREAL_VID             0x3318
#define HELEN_PRO_BOOT        0x0441  /* 1089 */
#define HELEN_PRO_KERNEL      0x0442  /* 1090 */

#define PKT_SIZE              64
#define PAYLOAD_OFS           22
#define MAX_CHUNK             42      /* 64 - 22 */
#define HDR_OVERHEAD          17

#define MSG_READ_ID           0x0015  /* 21 */
#define MSG_READ_DP           0x0016  /* 22 */
#define MSG_READ_MCU          0x0026  /* 38 */
#define MSG_JUMP_PREPARE      0x003E  /* 62 */
#define MSG_MCU_START         0x003F  /* 63 */
#define MSG_MCU_TRANSMIT      0x0040  /* 64 */
#define MSG_MCU_FINISH        0x0041  /* 65 */
#define MSG_BOOT_JUMP         0x0042  /* 66 */
#define MSG_KERNEL_JUMP       0x0044  /* 68 */
#define MSG_READ_DEVICE       0x00DF  /* 223 */
#define MSG_READ_OSD          0x00E1  /* 225 */

#define DEFAULT_STOCK_FW_PATH "fw/mcu_stock.bin"
#define EXPECTED_PROJECT_CODE 0x00001900u
#define EXPECTED_FW_TYPE      0x00000001u
#define EXPECTED_FW_SIZE      190520u

/* ---------------- CRCs ---------------- */

static uint32_t g_ieee_crc_table[256];

static void init_ieee_crc32(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        g_ieee_crc_table[i] = c;
    }
}

static uint32_t calc_ieee_crc32(const uint8_t *data, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c = g_ieee_crc_table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

/* Container CRC-32: poly=0xF4ACFB13, init=0, non-reflected, xorout=0 */
static uint32_t calc_fw_container_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= ((uint32_t)data[i] << 24);
        for (int b = 0; b < 8; b++) {
            if (crc & 0x80000000u) {
                crc = (crc << 1) ^ 0xF4ACFB13u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static const char *status_name(uint8_t s) {
    switch (s) {
        case 0: return "Success";
        case 1: return "Failure";
        case 2: return "Invalid Argument";
        case 3: return "Not Enough Memory";
        case 4: return "Unsupported CMD";
        case 5: return "CRC Mismatch";
        case 6: return "Ver Mismatch";
        case 7: return "Msg ID Mismatch";
        case 8: return "Msg STX Mismatch";
        case 9: return "Code Not Written";
        case 10: return "Busy";
        case 11: return "File Can't Written";
        case 14: return "CMD Execute Failure";
        case 18: return "Invalid Format";
        case 19: return "Invalid Value";
        case 250: return "Continue";
        default: return "Unknown";
    }
}

/* ---------------- Firmware Loader & Validator ---------------- */

typedef struct {
    uint8_t *buf;
    size_t   len;
    uint32_t header_crc;
    uint32_t fw_len;
    uint32_t project_code;
    uint32_t fw_type;
    char     hdr_version[21];
    char     build_date[15];
    char     code_version[21];
} FwImage;

static int load_and_validate_fw(const char *path, FwImage *fw) {
    memset(fw, 0, sizeof(*fw));
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[ERROR] Cannot open firmware file: %s\n", path);
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long fsize = ftell(f);
    if (fsize < 64 || fsize > 1024 * 1024) {
        fprintf(stderr, "[ERROR] Invalid file size: %ld\n", fsize);
        fclose(f);
        return -1;
    }
    rewind(f);
    fw->buf = (uint8_t *)malloc((size_t)fsize);
    if (!fw->buf) { fclose(f); return -1; }
    if (fread(fw->buf, 1, (size_t)fsize, f) != (size_t)fsize) {
        fprintf(stderr, "[ERROR] Failed reading firmware file\n");
        free(fw->buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    fw->len = (size_t)fsize;

    fw->header_crc   = rd_u32_le(fw->buf + 0);
    fw->fw_len       = rd_u32_le(fw->buf + 4);
    fw->project_code = rd_u32_le(fw->buf + 8);
    fw->fw_type      = rd_u32_le(fw->buf + 12);
    memcpy(fw->hdr_version, fw->buf + 16, 20);
    fw->hdr_version[20] = '\0';
    memcpy(fw->build_date, fw->buf + 36, 14);
    fw->build_date[14] = '\0';

    if (fw->len != EXPECTED_FW_SIZE) {
        fprintf(stderr, "[ERROR] Unexpected MCU image size: %zu (expected %u)\n", fw->len, EXPECTED_FW_SIZE);
        free(fw->buf);
        return -1;
    }
    if (fw->fw_len != fw->len - 8) {
        fprintf(stderr, "[ERROR] Header fwLength=%u does not match fileSize-8=%zu\n", fw->fw_len, fw->len - 8);
        free(fw->buf);
        return -1;
    }
    if (fw->project_code != EXPECTED_PROJECT_CODE) {
        fprintf(stderr, "[ERROR] Unexpected projectCode=0x%08X (expected 0x%08X)\n",
                fw->project_code, EXPECTED_PROJECT_CODE);
        free(fw->buf);
        return -1;
    }
    if (fw->fw_type != EXPECTED_FW_TYPE) {
        fprintf(stderr, "[ERROR] Unexpected fwType=%u (expected %u = MCU)\n", fw->fw_type, EXPECTED_FW_TYPE);
        free(fw->buf);
        return -1;
    }

    uint32_t calc_crc = calc_fw_container_crc32(fw->buf + 8, fw->fw_len);
    if (calc_crc != fw->header_crc) {
        fprintf(stderr, "[ERROR] Container CRC mismatch! header=0x%08X computed=0x%08X\n",
                fw->header_crc, calc_crc);
        free(fw->buf);
        return -1;
    }

    /* Cortex-M vector table sanity at file offset 0x40 (VA 0x0000F000) */
    uint32_t init_sp = rd_u32_le(fw->buf + 0x40);
    uint32_t reset_v = rd_u32_le(fw->buf + 0x44);
    if ((init_sp & 0xFFF00000u) != 0x20000000u || (reset_v & 1u) == 0 || reset_v < 0x0000F000u || reset_v > 0x00040000u) {
        fprintf(stderr, "[ERROR] Vector table sanity failed! SP=0x%08X Reset=0x%08X\n", init_sp, reset_v);
        free(fw->buf);
        return -1;
    }

    /* Embedded READ-MCU (0x0026) ASCII string at file offset 0xB8A8 (VA 0x1A868) */
    memcpy(fw->code_version, fw->buf + 0xB8A8, 20);
    fw->code_version[20] = '\0';

    printf("[OK] Validated firmware: %s\n", path);
    printf("     size=%zu B, projectCode=0x%04X, fwType=%u (MCU), CRC=0x%08X\n",
           fw->len, fw->project_code, fw->fw_type, fw->header_crc);
    printf("     hdrVersion=\"%s\", buildDate=\"%s\", codeVersion=\"%s\"\n",
           fw->hdr_version, fw->build_date, fw->code_version);
    printf("     vectors: SP=0x%08X, Reset=0x%08X\n", init_sp, reset_v);
    return 0;
}

/* ---------------- IOKit HID Session ---------------- */

typedef struct {
    IOHIDManagerRef mgr;
    IOHIDDeviceRef  dev;
    uint16_t        pid;
    uint8_t         in_buf[PKT_SIZE];
    uint8_t         reply[PKT_SIZE];
    CFIndex         reply_len;
    volatile int    got_reply;
    volatile int    bad_crc;
    uint16_t        expect_msgid;
} HidSession;

static int get_int_prop(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef ref = IOHIDDeviceGetProperty(dev, key);
    int val = -1;
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, &val);
    }
    return val;
}

static int get_usb_interface_number(IOHIDDeviceRef dev) {
    io_service_t svc = IOHIDDeviceGetService(dev);
    io_registry_entry_t cur = svc;
    int iface_num = -1;
    for (int depth = 0; depth < 5 && cur; depth++) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(cur, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
        if (p) {
            if (CFGetTypeID(p) == CFNumberGetTypeID()) {
                CFNumberGetValue((CFNumberRef)p, kCFNumberIntType, &iface_num);
            }
            CFRelease(p);
            break;
        }
        io_registry_entry_t parent = 0;
        if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS) break;
        if (cur != svc) IOObjectRelease(cur);
        cur = parent;
    }
    if (cur && cur != svc) IOObjectRelease(cur);
    return iface_num;
}

static void hid_input_cb(void *context, IOReturn result, void *sender,
                         IOHIDReportType type, uint32_t reportID,
                         uint8_t *report, CFIndex reportLength) {
    (void)result; (void)sender; (void)type; (void)reportID;
    HidSession *s = (HidSession *)context;
    if (reportLength < 22 || report[0] != 0xFD) return;

    uint16_t mid = rd_u16_le(report + 15);
    if (mid != s->expect_msgid) return;

    uint16_t rlen = rd_u16_le(report + 5);
    if (rlen < 18 || (size_t)(5 + rlen) > (size_t)reportLength) {
        s->bad_crc = 1;
        return;
    }
    uint32_t wire_crc = rd_u32_le(report + 1);
    uint32_t calc_crc = calc_ieee_crc32(report + 5, rlen);
    if (wire_crc != calc_crc) {
        s->bad_crc = 1;
        fprintf(stderr, "\n[WARN] Reply CRC mismatch for msgId=0x%04X (wire=0x%08X calc=0x%08X)\n",
                mid, wire_crc, calc_crc);
        return;
    }

    CFIndex copy_len = reportLength > PKT_SIZE ? PKT_SIZE : reportLength;
    memcpy(s->reply, report, (size_t)copy_len);
    s->reply_len = copy_len;
    s->got_reply = 1;
    CFRunLoopStop(CFRunLoopGetCurrent());
}

static void hid_close(HidSession *s) {
    if (s->dev) {
        IOHIDDeviceUnscheduleFromRunLoop(s->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        IOHIDDeviceClose(s->dev, kIOHIDOptionsTypeNone);
        s->dev = NULL;
    }
    if (s->mgr) {
        IOHIDManagerClose(s->mgr, kIOHIDOptionsTypeNone);
        CFRelease(s->mgr);
        s->mgr = NULL;
    }
}

static int hid_open_pid(HidSession *s, uint16_t pid, int verbose) {
    memset(s, 0, sizeof(*s));
    s->pid = pid;
    s->mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!s->mgr) return -1;

    CFMutableDictionaryRef match = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int vid_i = XREAL_VID, pid_i = (int)pid;
    CFNumberRef vidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid_i);
    CFNumberRef pidNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid_i);
    CFDictionarySetValue(match, CFSTR(kIOHIDVendorIDKey), vidNum);
    CFDictionarySetValue(match, CFSTR(kIOHIDProductIDKey), pidNum);
    IOHIDManagerSetDeviceMatching(s->mgr, match);
    CFRelease(vidNum);
    CFRelease(pidNum);
    CFRelease(match);

    if (IOHIDManagerOpen(s->mgr, kIOHIDOptionsTypeNone) != kIOReturnSuccess) {
        CFRelease(s->mgr);
        s->mgr = NULL;
        return -1;
    }

    CFSetRef devs = IOHIDManagerCopyDevices(s->mgr);
    if (!devs || CFSetGetCount(devs) == 0) {
        if (devs) CFRelease(devs);
        hid_close(s);
        return -1;
    }

    CFIndex count = CFSetGetCount(devs);
    IOHIDDeviceRef *arr = (IOHIDDeviceRef *)calloc((size_t)count, sizeof(IOHIDDeviceRef));
    CFSetGetValues(devs, (const void **)arr);

    if (verbose) {
        printf("Found %ld HID interface(s) for 0x%04X:0x%04X:\n", (long)count, XREAL_VID, pid);
    }

    IOHIDDeviceRef chosen = NULL;
    IOHIDDeviceRef fallback_64 = NULL;
    for (CFIndex i = 0; i < count; i++) {
        int iface   = get_usb_interface_number(arr[i]);
        int max_in  = get_int_prop(arr[i], CFSTR(kIOHIDMaxInputReportSizeKey));
        int max_out = get_int_prop(arr[i], CFSTR(kIOHIDMaxOutputReportSizeKey));
        int upage   = get_int_prop(arr[i], CFSTR(kIOHIDPrimaryUsagePageKey));
        int usage   = get_int_prop(arr[i], CFSTR(kIOHIDPrimaryUsageKey));
        if (verbose) {
            printf("  HID[%ld]: bInterfaceNumber=%d usagePage=0x%X usage=0x%X maxIn=%d maxOut=%d\n",
                   (long)i, iface, upage, usage, max_in, max_out);
        }
        if (iface == 0 && max_in == PKT_SIZE && max_out == PKT_SIZE) {
            chosen = arr[i];
        }
        if (!fallback_64 && max_in == PKT_SIZE && max_out == PKT_SIZE) {
            fallback_64 = arr[i];
        }
    }
    if (!chosen && count == 1) {
        chosen = fallback_64;
    }

    if (!chosen) {
        free(arr);
        CFRelease(devs);
        hid_close(s);
        return -1;
    }

    IOReturn ret = IOHIDDeviceOpen(chosen, kIOHIDOptionsTypeNone);
    if (ret != kIOReturnSuccess) {
        fprintf(stderr, "[ERROR] IOHIDDeviceOpen(0x%04X) failed: 0x%x\n", pid, ret);
        free(arr);
        CFRelease(devs);
        hid_close(s);
        return -1;
    }

    s->dev = chosen;
    IOHIDDeviceRegisterInputReportCallback(s->dev, s->in_buf, sizeof(s->in_buf), hid_input_cb, s);
    IOHIDDeviceScheduleWithRunLoop(s->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

    free(arr);
    CFRelease(devs);
    return 0;
}

static int hid_wait_for_pid(HidSession *s, uint16_t pid, int initial_wait_ms, int timeout_ms) {
    printf("[WAIT] Waiting for USB 0x%04X:0x%04X (initial %dms, timeout %dms)...\n",
           XREAL_VID, pid, initial_wait_ms, timeout_ms);
    fflush(stdout);
    usleep((useconds_t)initial_wait_ms * 1000u);

    int elapsed = initial_wait_ms;
    while (elapsed <= timeout_ms) {
        if (hid_open_pid(s, pid, 1) == 0) {
            printf("[OK] Connected to 0x%04X:0x%04X after %dms\n", XREAL_VID, pid, elapsed);
            return 0;
        }
        usleep(500 * 1000);
        elapsed += 500;
    }
    fprintf(stderr, "[ERROR] Timed out waiting for 0x%04X:0x%04X\n", XREAL_VID, pid);
    return -1;
}

/* Send one 0xFD HID command and wait for CRC-verified response matching msgid.
 * Returns: 0 on status==0, >0 for device status error, -1 on transport/timeout error. */
static int hid_cmd(HidSession *s, uint16_t msgid, const uint8_t *payload, size_t payload_len,
                   double timeout_sec, uint8_t *out_status, uint8_t *out_data, size_t *out_data_len) {
    if (payload_len > MAX_CHUNK) {
        fprintf(stderr, "[ERROR] payload_len=%zu exceeds MAX_CHUNK=%d\n", payload_len, MAX_CHUNK);
        return -1;
    }

    uint8_t pkt[PKT_SIZE];
    memset(pkt, 0, sizeof(pkt));
    uint16_t len_field = (uint16_t)(HDR_OVERHEAD + payload_len);
    pkt[0]  = 0xFD;
    pkt[5]  = (uint8_t)(len_field & 0xFF);
    pkt[6]  = (uint8_t)((len_field >> 8) & 0xFF);
    pkt[15] = (uint8_t)(msgid & 0xFF);
    pkt[16] = (uint8_t)((msgid >> 8) & 0xFF);
    if (payload && payload_len > 0) {
        memcpy(pkt + PAYLOAD_OFS, payload, payload_len);
    }
    uint32_t crc = calc_ieee_crc32(pkt + 5, len_field);
    pkt[1] = (uint8_t)(crc & 0xFF);
    pkt[2] = (uint8_t)((crc >> 8) & 0xFF);
    pkt[3] = (uint8_t)((crc >> 16) & 0xFF);
    pkt[4] = (uint8_t)((crc >> 24) & 0xFF);

    s->got_reply = 0;
    s->bad_crc = 0;
    s->expect_msgid = msgid;

    IOReturn ret = IOHIDDeviceSetReport(s->dev, kIOHIDReportTypeOutput, 0, pkt, PKT_SIZE);
    if (ret != kIOReturnSuccess) {
        fprintf(stderr, "\n[ERROR] SetReport(msgId=0x%04X) failed: 0x%x\n", msgid, ret);
        return -1;
    }

    CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + timeout_sec;
    while (!s->got_reply) {
        double rem = deadline - CFAbsoluteTimeGetCurrent();
        if (rem <= 0.0) break;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, rem > 0.25 ? 0.25 : rem, true);
    }

    if (!s->got_reply) {
        fprintf(stderr, "\n[ERROR] Timeout waiting for msgId=0x%04X (%.1fs)\n", msgid, timeout_sec);
        return -1;
    }

    uint16_t rlen = rd_u16_le(s->reply + 5);
    uint8_t status = s->reply[PAYLOAD_OFS];
    if (out_status) *out_status = status;

    int dlen = (int)rlen - (HDR_OVERHEAD + 1);
    if (dlen < 0) dlen = 0;
    if (PAYLOAD_OFS + 1 + dlen > PKT_SIZE) dlen = PKT_SIZE - (PAYLOAD_OFS + 1);

    if (out_data && out_data_len) {
        size_t n = ((size_t)dlen < *out_data_len) ? (size_t)dlen : *out_data_len;
        memcpy(out_data, s->reply + PAYLOAD_OFS + 1, n);
        *out_data_len = n;
    }
    return (int)status;
}

static int read_ascii_field(HidSession *s, const char *label, uint16_t msgid, char *out, size_t out_sz) {
    uint8_t buf[PKT_SIZE];
    size_t blen = sizeof(buf);
    uint8_t st = 0xFF;
    int rc = hid_cmd(s, msgid, NULL, 0, 2.0, &st, buf, &blen);
    if (rc != 0) {
        printf("  %-12s (0x%04X): FAILED (rc=%d, status=%u %s)\n", label, msgid, rc, st, status_name(st));
        return -1;
    }
    size_t n = blen < (out_sz - 1) ? blen : (out_sz - 1);
    size_t k = 0;
    for (; k < n && buf[k] != 0; k++) {
        out[k] = (buf[k] >= 32 && buf[k] <= 126) ? (char)buf[k] : '.';
    }
    out[k] = '\0';
    printf("  %-12s (0x%04X): \"%s\"\n", label, msgid, out);
    return 0;
}

static int probe_device(char *device_out, size_t device_sz, char *mcu_out, size_t mcu_sz, int *is_boot) {
    HidSession s;
    if (hid_open_pid(&s, HELEN_PRO_KERNEL, 1) == 0) {
        *is_boot = 0;
        printf("[PROBE] Device is in KERNEL mode (0x%04X:0x%04X)\n", XREAL_VID, HELEN_PRO_KERNEL);
        char tmp[64];
        read_ascii_field(&s, "READ-DEVICE", MSG_READ_DEVICE, device_out ? device_out : tmp, device_out ? device_sz : sizeof(tmp));
        read_ascii_field(&s, "READ-MCU",    MSG_READ_MCU,    mcu_out ? mcu_out : tmp, mcu_out ? mcu_sz : sizeof(tmp));
        read_ascii_field(&s, "READ-DP",     MSG_READ_DP,     tmp, sizeof(tmp));
        read_ascii_field(&s, "READ-OSD",    MSG_READ_OSD,    tmp, sizeof(tmp));
        read_ascii_field(&s, "READ-ID",     MSG_READ_ID,     tmp, sizeof(tmp));
        hid_close(&s);
        return 0;
    }
    if (hid_open_pid(&s, HELEN_PRO_BOOT, 1) == 0) {
        *is_boot = 1;
        printf("[PROBE] Device is in BOOT mode (0x%04X:0x%04X) — ready for recovery/flashing!\n",
               XREAL_VID, HELEN_PRO_BOOT);
        hid_close(&s);
        return 0;
    }
    fprintf(stderr, "[ERROR] No xbx a01+ found in KERNEL (0x%04X) or BOOT (0x%04X) mode.\n",
            HELEN_PRO_KERNEL, HELEN_PRO_BOOT);
    return -1;
}

/* ---------------- Flash Execution ---------------- */

static int do_flash(const FwImage *fw) {
    char dev_id[64] = {0}, mcu_ver[64] = {0};
    int is_boot = 0;

    if (probe_device(dev_id, sizeof(dev_id), mcu_ver, sizeof(mcu_ver), &is_boot) != 0) {
        return -1;
    }

    HidSession s;
    if (!is_boot) {
        if (strcmp(dev_id, "P1012010") != 0) {
            fprintf(stderr, "[ABORT] Connected device \"%s\" is NOT P1012010 (xbx a01+)!\n", dev_id);
            return -1;
        }
        if (hid_open_pid(&s, HELEN_PRO_KERNEL, 0) != 0) {
            fprintf(stderr, "[ERROR] Failed to reopen KERNEL HID device.\n");
            return -1;
        }

        uint8_t st = 0xFF;
        printf("[STEP 1/6] Sending JUMP-PREPARE (0x%04X)...\n", MSG_JUMP_PREPARE);
        fflush(stdout);
        int rc = hid_cmd(&s, MSG_JUMP_PREPARE, NULL, 0, 16.0, &st, NULL, NULL);
        if (rc != 0) {
            fprintf(stderr, "[ABORT] JUMP-PREPARE failed: rc=%d status=%u (%s)\n", rc, st, status_name(st));
            hid_close(&s);
            return -1;
        }
        printf("  -> JUMP-PREPARE OK\n");

        printf("[STEP 2/6] Sending JUMP to Bootloader (0x%04X)...\n", MSG_KERNEL_JUMP);
        fflush(stdout);
        rc = hid_cmd(&s, MSG_KERNEL_JUMP, NULL, 0, 16.0, &st, NULL, NULL);
        if (rc != 0) {
            fprintf(stderr, "[WARN] JUMP (0x0044) returned rc=%d status=%u (%s) — checking if device rebooted...\n",
                    rc, st, status_name(st));
        } else {
            printf("  -> JUMP OK\n");
        }
        hid_close(&s);

        if (hid_wait_for_pid(&s, HELEN_PRO_BOOT, 2000, 15000) != 0) {
            fprintf(stderr, "[ERROR] Device did not enter Boot mode (0x%04X).\n", HELEN_PRO_BOOT);
            return -1;
        }
    } else {
        printf("[INFO] Already in BOOT mode (0x%04X) — skipping JUMP-PREPARE/JUMP.\n", HELEN_PRO_BOOT);
        if (hid_open_pid(&s, HELEN_PRO_BOOT, 1) != 0) {
            fprintf(stderr, "[ERROR] Failed to open BOOT HID device.\n");
            return -1;
        }
    }

    /* Step 3: MCU-START (msgId 63) — first 64 bytes in 42B + 22B chunks (30s timeout for flash erase) */
    printf("[STEP 3/6] Sending MCU-START (0x%04X, 64B header in 42B+22B chunks)...\n", MSG_MCU_START);
    fflush(stdout);
    size_t hdr_sent = 0;
    int hdr_chunk = 0;
    while (hdr_sent < 64) {
        size_t chunk = (64 - hdr_sent > MAX_CHUNK) ? MAX_CHUNK : (64 - hdr_sent);
        uint8_t st = 0xFF;
        int rc = hid_cmd(&s, MSG_MCU_START, fw->buf + hdr_sent, chunk, 30.0, &st, NULL, NULL);
        hdr_chunk++;
        if (rc != 0) {
            fprintf(stderr, "[ABORT] MCU-START chunk %d (%zuB) failed: rc=%d status=%u (%s)\n",
                    hdr_chunk, chunk, rc, st, status_name(st));
            fprintf(stderr, "[NOTE] Device remains in BOOT (0x%04X). Run --restore to flash stock firmware.\n",
                    HELEN_PRO_BOOT);
            hid_close(&s);
            return -1;
        }
        hdr_sent += chunk;
        printf("  -> MCU-START chunk %d (%zu/%d B) OK\n", hdr_chunk, hdr_sent, 64);
        fflush(stdout);
    }

    /* Step 4: MCU-TRANSMIT (msgId 64) — remaining bytes [64..fw->len) in 42B chunks */
    size_t payload_total = fw->len - 64;
    size_t total_chunks = (payload_total + MAX_CHUNK - 1) / MAX_CHUNK;
    printf("[STEP 4/6] Sending MCU-TRANSMIT (0x%04X, %zu B in %zu chunks of <=42B)...\n",
           MSG_MCU_TRANSMIT, payload_total, total_chunks);
    fflush(stdout);

    size_t off = 64;
    size_t idx = 0;
    time_t t0 = time(NULL);
    while (off < fw->len) {
        size_t chunk = (fw->len - off > MAX_CHUNK) ? MAX_CHUNK : (fw->len - off);
        uint8_t st = 0xFF;
        int rc = hid_cmd(&s, MSG_MCU_TRANSMIT, fw->buf + off, chunk, 16.0, &st, NULL, NULL);
        idx++;
        if (rc != 0) {
            fprintf(stderr, "\n[ABORT] MCU-TRANSMIT chunk %zu/%zu (off=0x%zX len=%zu) failed: rc=%d status=%u (%s)\n",
                    idx, total_chunks, off, chunk, rc, st, status_name(st));
            fprintf(stderr, "[NOTE] Device remains in BOOT (0x%04X). Run --restore to flash stock firmware.\n",
                    HELEN_PRO_BOOT);
            hid_close(&s);
            return -1;
        }
        off += chunk;
        if (idx % 500 == 0 || off == fw->len) {
            int pct = (int)((off - 64) * 100 / payload_total);
            printf("  -> %3d%% (%zu/%zu chunks, %zu/%zu B, %lds)\n",
                   pct, idx, total_chunks, off - 64, payload_total, (long)(time(NULL) - t0));
            fflush(stdout);
        }
    }

    /* Step 5: MCU-FINISH (msgId 65) */
    printf("[STEP 5/6] Sending MCU-FINISH (0x%04X)...\n", MSG_MCU_FINISH);
    fflush(stdout);
    {
        uint8_t st = 0xFF;
        int rc = hid_cmd(&s, MSG_MCU_FINISH, NULL, 0, 30.0, &st, NULL, NULL);
        if (rc != 0) {
            fprintf(stderr, "[ABORT] MCU-FINISH failed: rc=%d status=%u (%s)\n", rc, st, status_name(st));
            fprintf(stderr, "[NOTE] Bootloader rejected image. Device stays in BOOT (0x%04X).\n", HELEN_PRO_BOOT);
            fprintf(stderr, "[NOTE] Run --restore to flash stock firmware before unplugging!\n");
            hid_close(&s);
            return -1;
        }
        printf("  -> MCU-FINISH OK (bootloader accepted image!)\n");
        fflush(stdout);
    }

    /* Step 6: JUMP (msgId 66) back to KERNEL (0x0442) */
    printf("[STEP 6/6] Sending JUMP to Kernel (0x%04X)...\n", MSG_BOOT_JUMP);
    fflush(stdout);
    {
        uint8_t st = 0xFF;
        int rc = hid_cmd(&s, MSG_BOOT_JUMP, NULL, 0, 16.0, &st, NULL, NULL);
        if (rc != 0) {
            printf("  -> JUMP (0x0042) returned rc=%d status=%u (%s) (may have already rebooted)\n",
                   rc, st, status_name(st));
        } else {
            printf("  -> JUMP OK\n");
        }
    }
    hid_close(&s);

    if (hid_wait_for_pid(&s, HELEN_PRO_KERNEL, 2000, 15000) != 0) {
        fprintf(stderr, "[ERROR] Device did not come back in KERNEL mode (0x%04X)!\n", HELEN_PRO_KERNEL);
        fprintf(stderr, "[HINT] Run --probe to check if it fell back to BOOT mode (0x%04X).\n", HELEN_PRO_BOOT);
        return -1;
    }

    printf("[VERIFY] Querying live device after reboot:\n");
    char after_dev[64] = {0}, after_mcu[64] = {0}, tmp[64] = {0};
    read_ascii_field(&s, "READ-DEVICE", MSG_READ_DEVICE, after_dev, sizeof(after_dev));
    read_ascii_field(&s, "READ-MCU",    MSG_READ_MCU,    after_mcu, sizeof(after_mcu));
    read_ascii_field(&s, "READ-DP",     MSG_READ_DP,     tmp, sizeof(tmp));
    read_ascii_field(&s, "READ-OSD",    MSG_READ_OSD,    tmp, sizeof(tmp));
    hid_close(&s);

    if (strcmp(after_mcu, fw->code_version) == 0) {
        printf("[SUCCESS] Live MCU version \"%s\" matches flashed image!\n", after_mcu);
        return 0;
    } else {
        fprintf(stderr, "[WARN] Live MCU version \"%s\" != expected \"%s\"!\n", after_mcu, fw->code_version);
        return 1;
    }
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --probe\n"
            "  %s --dry-run <fw.bin>\n"
            "  %s --flash <fw.bin>\n"
            "  %s --restore [stock_mcu.bin]   (default: %s)\n",
            prog, prog, prog, prog, DEFAULT_STOCK_FW_PATH);
}

int main(int argc, char **argv) {
    init_ieee_crc32();

    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "--probe") == 0) {
        int is_boot = 0;
        return probe_device(NULL, 0, NULL, 0, &is_boot) == 0 ? 0 : 1;
    }

    const char *fw_path = NULL;
    int dry_run = 0;

    if (strcmp(argv[1], "--dry-run") == 0 && argc == 3) {
        dry_run = 1;
        fw_path = argv[2];
    } else if (strcmp(argv[1], "--flash") == 0 && argc == 3) {
        fw_path = argv[2];
    } else if (strcmp(argv[1], "--restore") == 0 && (argc == 2 || argc == 3)) {
        fw_path = (argc == 3) ? argv[2] : DEFAULT_STOCK_FW_PATH;
    } else {
        usage(argv[0]);
        return 2;
    }

    FwImage fw;
    if (load_and_validate_fw(fw_path, &fw) != 0) {
        return 1;
    }

    if (dry_run) {
        size_t payload_total = fw.len - 64;
        size_t chunks = (payload_total + MAX_CHUNK - 1) / MAX_CHUNK;
        printf("[DRY-RUN] Plan: MCU-START=2 chunks (42B+22B), MCU-TRANSMIT=%zu chunks (last=%zuB)\n",
               chunks, payload_total % MAX_CHUNK ? payload_total % MAX_CHUNK : MAX_CHUNK);
        int is_boot = 0;
        char dev_id[64] = {0}, mcu_ver[64] = {0};
        int rc = probe_device(dev_id, sizeof(dev_id), mcu_ver, sizeof(mcu_ver), &is_boot);
        if (rc == 0 && !is_boot && strcmp(dev_id, "P1012010") != 0) {
            fprintf(stderr, "[ERROR] Connected device \"%s\" != P1012010\n", dev_id);
            rc = -1;
        }
        free(fw.buf);
        if (rc == 0) {
            printf("[DRY-RUN] All offline + live read-only checks PASSED. No commands sent to device.\n");
            return 0;
        }
        return 1;
    }

    int rc = do_flash(&fw);
    free(fw.buf);
    return rc == 0 ? 0 : 1;
}
