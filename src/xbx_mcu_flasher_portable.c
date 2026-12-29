/*
 * xbx_mcu_flasher_portable.c — Linux (hidraw) / Windows (HID) MCU flasher &
 * recovery tool for XREAL xbx a01+ (helen_pro / P1012010).
 *
 * Port of miketako3/xbx-a01-plus-fw-patch (MIT):
 *   https://github.com/miketako3/xbx-a01-plus-fw-patch
 *
 * The USB-HID protocol, firmware validation and flash flow are unchanged from
 * the upstream macOS tool. Only the HID transport layer is reimplemented:
 *   - Linux  : /dev/hidraw* (sysfs enumeration, poll() for reads)
 *   - Windows: SetupAPI + HID class driver (overlapped I/O)
 *
 * Implements the Helen MCU USB HID OTA protocol:
 *   - VID 0x3318, Kernel PID 0x0442 (1090), Boot PID 0x0441 (1089)
 *   - 64-byte HID Output/Input reports, Report ID 0, 0xFD framing, IEEE CRC-32
 *   - Kernel (0x0442): JUMP-PREPARE (62) -> JUMP (68) -> wait for Boot (0x0441)
 *   - Boot   (0x0441): MCU-START (63, header 64B in 42B+22B) -> MCU-TRANSMIT
 *                      (64, 42B chunks) -> MCU-FINISH (65) -> JUMP (66) -> wait
 *                      for Kernel (0x0442)
 *
 * Usage:
 *   ./build/xbx_mcu_flasher_portable --probe
 *   ./build/xbx_mcu_flasher_portable --check <fw.bin>       (offline validation)
 *   ./build/xbx_mcu_flasher_portable --dry-run <fw.bin>
 *   ./build/xbx_mcu_flasher_portable --flash <fw.bin>
 *   ./build/xbx_mcu_flasher_portable --restore [stock]      (default fw/mcu_stock.bin)
 *
 * WARNING: flashing modified firmware can brick the glasses. Use at your own
 * risk. Never unplug during flashing.
 */

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#else
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <limits.h>
#endif

#if !defined(_WIN32) && !defined(__linux__)
#error "This portable flasher supports Linux and Windows only; use src/xbx_mcu_flasher.c on macOS."
#endif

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

/* ---------------- small platform helpers ---------------- */

static void sleep_ms(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        /* retry */
    }
#endif
}

static double now_sec(void) {
#if defined(_WIN32)
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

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

/* ---------------- HID transport ---------------- */

typedef struct {
#if defined(_WIN32)
    HANDLE dev;
    HANDLE ev;
    int    input_len;
    int    output_len;
#else
    int    fd;
#endif
    uint16_t pid;
} HidSession;

static void hid_close(HidSession *s) {
#if defined(_WIN32)
    if (s->dev) {
        CloseHandle(s->dev);
        s->dev = NULL;
    }
    if (s->ev) {
        CloseHandle(s->ev);
        s->ev = NULL;
    }
#else
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
#endif
    s->pid = 0;
}

#if defined(_WIN32)

static int win_iface_from_path(const char *path) {
    char low[1024];
    size_t n = strlen(path);
    if (n >= sizeof(low)) n = sizeof(low) - 1;
    for (size_t i = 0; i < n; i++) {
        char c = path[i];
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    low[n] = '\0';

    const char *p = low;
    while ((p = strstr(p, "mi_")) != NULL) {
        char *end = NULL;
        long v = strtol(p + 3, &end, 16);
        if (end != p + 3) return (int)v;
        p += 3;
    }
    return -1;
}

typedef struct {
    char path[1024];
    int  iface;
    int  in_len;
    int  out_len;
    int  sizes_ok;
} WinCandidate;

static int win_io(HANDLE h, HANDLE ev, int is_write, void *buf, DWORD len,
                  DWORD timeout_ms, DWORD *done) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = ev;
    ResetEvent(ev);

    BOOL ok = is_write ? WriteFile(h, buf, len, done, &ov)
                       : ReadFile(h, buf, len, done, &ov);
    if (!ok) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            fprintf(stderr, "\n[ERROR] %sFile failed: winerr=%lu\n",
                    is_write ? "Write" : "Read", (unsigned long)e);
            return -1;
        }
    }

    DWORD w = WaitForSingleObject(ev, timeout_ms);
    if (w == WAIT_OBJECT_0) {
        if (!GetOverlappedResult(h, &ov, done, FALSE)) {
            fprintf(stderr, "\n[ERROR] GetOverlappedResult failed: winerr=%lu\n",
                    (unsigned long)GetLastError());
            return -1;
        }
        return 1;
    }

    CancelIoEx(h, &ov);
    if (w == WAIT_TIMEOUT) {
        DWORD cw = WaitForSingleObject(ev, 5000);
        if (cw == WAIT_OBJECT_0) return 0;
        fprintf(stderr, "\n[ERROR] timed-out HID I/O did not cancel: %lu\n",
                (unsigned long)cw);
        return -1;
    }
    WaitForSingleObject(ev, 5000);
    fprintf(stderr, "\n[ERROR] WaitForSingleObject failed: %lu\n", (unsigned long)w);
    return -1;
}

static int hid_open_pid(HidSession *s, uint16_t pid, int verbose) {
    memset(s, 0, sizeof(*s));
    s->dev = INVALID_HANDLE_VALUE;
    s->pid = pid;

    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO info = SetupDiGetClassDevsA(&guid, NULL, NULL,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[ERROR] SetupDiGetClassDevs failed: winerr=%lu\n",
                (unsigned long)GetLastError());
        return -1;
    }

    WinCandidate cands[16];
    int ncand = 0;
    int valid_count = 0;
    int chosen = -1;
    int fallback = -1;

    for (DWORD i = 0; ; i++) {
        SP_DEVICE_INTERFACE_DATA ifdata;
        memset(&ifdata, 0, sizeof(ifdata));
        ifdata.cbSize = sizeof(ifdata);
        if (!SetupDiEnumDeviceInterfaces(info, NULL, &guid, i, &ifdata)) {
            break;
        }

        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailA(info, &ifdata, NULL, 0, &needed, NULL);
        if (needed == 0) continue;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail =
            (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)malloc(needed);
        if (!detail) continue;
        memset(detail, 0, needed);
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (!SetupDiGetDeviceInterfaceDetailA(info, &ifdata, detail, needed, NULL, NULL)) {
            free(detail);
            continue;
        }
        const char *path = detail->DevicePath;

        HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            free(detail);
            continue;
        }

        HIDD_ATTRIBUTES attr;
        memset(&attr, 0, sizeof(attr));
        attr.Size = sizeof(attr);
        if (!HidD_GetAttributes(h, &attr) ||
            attr.VendorID != XREAL_VID || attr.ProductID != pid) {
            CloseHandle(h);
            free(detail);
            continue;
        }

        int in_len = -1, out_len = -1;
        PHIDP_PREPARSED_DATA pp = NULL;
        HIDP_CAPS caps;
        memset(&caps, 0, sizeof(caps));
        if (HidD_GetPreparsedData(h, &pp)) {
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                in_len = (int)caps.InputReportByteLength;
                out_len = (int)caps.OutputReportByteLength;
            }
            HidD_FreePreparsedData(pp);
        }
        CloseHandle(h);

        int iface = win_iface_from_path(path);
        if (verbose) {
            printf("  HID[%lu]: bInterfaceNumber=%d inLen=%d outLen=%d path=%s\n",
                   (unsigned long)i, iface, in_len, out_len, path);
        }

        if (ncand < (int)(sizeof(cands) / sizeof(cands[0]))) {
            WinCandidate *c = &cands[ncand++];
            strncpy(c->path, path, sizeof(c->path) - 1);
            c->path[sizeof(c->path) - 1] = '\0';
            c->iface = iface;
            c->in_len = in_len;
            c->out_len = out_len;
            c->sizes_ok = ((in_len == 64 || in_len == 65) &&
                           (out_len == 64 || out_len == 65));
            if (c->sizes_ok) {
                valid_count++;
                if (fallback < 0) fallback = ncand - 1;
                if (iface == 0) chosen = ncand - 1;
            }
        }
        free(detail);
    }
    SetupDiDestroyDeviceInfoList(info);

    if (verbose) {
        printf("Found %d HID interface(s) for 0x%04X:0x%04X:\n", valid_count, XREAL_VID, pid);
    }

    if (chosen < 0 && valid_count == 1) chosen = fallback;
    if (chosen < 0) {
        fprintf(stderr, "[ERROR] No usable HID interface (interface 0, 64-byte reports) "
                        "for 0x%04X:0x%04X\n", XREAL_VID, pid);
        return -1;
    }

    WinCandidate *c = &cands[chosen];
    s->dev = CreateFileA(c->path, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (s->dev == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[ERROR] CreateFile(0x%04X) failed: winerr=%lu\n",
                pid, (unsigned long)GetLastError());
        s->dev = NULL;
        return -1;
    }
    s->ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!s->ev) {
        fprintf(stderr, "[ERROR] CreateEvent failed: winerr=%lu\n",
                (unsigned long)GetLastError());
        hid_close(s);
        return -1;
    }
    s->input_len = c->in_len;
    s->output_len = c->out_len;
    return 0;
}

static int hid_write_report(HidSession *s, const uint8_t pkt[PKT_SIZE]) {
    uint8_t buf[PKT_SIZE + 1];
    DWORD len;
    if (s->output_len == 65) {
        buf[0] = 0x00; /* Windows wants the report ID byte prepended */
        memcpy(buf + 1, pkt, PKT_SIZE);
        len = 65;
    } else if (s->output_len == 64) {
        memcpy(buf, pkt, PKT_SIZE);
        len = 64;
    } else {
        fprintf(stderr, "[ERROR] Unsupported HID output report length %d\n", s->output_len);
        return -1;
    }
    DWORD done = 0;
    int r = win_io(s->dev, s->ev, 1, buf, len, 10000, &done);
    if (r <= 0) {
        fprintf(stderr, "\n[ERROR] HID write %s (len=%lu, done=%lu)\n",
                r == 0 ? "timeout" : "failed", (unsigned long)len, (unsigned long)done);
        return -1;
    }
    return 0;
}

static int hid_read_report(HidSession *s, uint8_t out[PKT_SIZE], int timeout_ms) {
    uint8_t buf[PKT_SIZE + 1];
    DWORD len = (s->input_len == 65) ? 65u : 64u;
    DWORD done = 0;
    memset(buf, 0, sizeof(buf));
    int r = win_io(s->dev, s->ev, 0, buf, len, (DWORD)(timeout_ms < 0 ? 0 : timeout_ms), &done);
    if (r <= 0) return r;
    if (done == 65 && buf[0] == 0x00) {
        memcpy(out, buf + 1, PKT_SIZE);
    } else if (done >= PKT_SIZE) {
        memcpy(out, buf, PKT_SIZE);
    } else {
        memset(out, 0, PKT_SIZE);
        memcpy(out, buf, (size_t)done);
    }
    return 1;
}

#else /* Linux hidraw */

static int read_small_file(const char *path, char *buf, size_t bufsz) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, bufsz - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static int hidraw_match(const char *name, uint16_t pid, int *iface_out) {
    char path[PATH_MAX + 64];
    char uevent[1024];

    snprintf(path, sizeof(path), "/sys/class/hidraw/%s/device/uevent", name);
    if (read_small_file(path, uevent, sizeof(uevent)) < 0) return 0;

    unsigned bus = 0, vendor = 0, product = 0;
    const char *p = strstr(uevent, "HID_ID=");
    if (!p || sscanf(p, "HID_ID=%x:%x:%x", &bus, &vendor, &product) != 3) return 0;
    (void)bus;
    if (vendor != XREAL_VID || product != pid) return 0;

    *iface_out = -1;
    snprintf(path, sizeof(path), "/sys/class/hidraw/%s/device", name);
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) {
        char *slash = strrchr(resolved, '/');
        if (slash) {
            *slash = '\0';
            snprintf(path, sizeof(path), "%s/bInterfaceNumber", resolved);
            char ibuf[32];
            if (read_small_file(path, ibuf, sizeof(ibuf)) > 0) {
                char *end = NULL;
                long v = strtol(ibuf, &end, 16);
                if (end != ibuf) *iface_out = (int)v;
            }
        }
    }
    return 1;
}

static int hid_open_pid(HidSession *s, uint16_t pid, int verbose) {
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    s->pid = pid;

    DIR *dir = opendir("/sys/class/hidraw");
    if (!dir) {
        fprintf(stderr, "[ERROR] Cannot open /sys/class/hidraw: %s\n", strerror(errno));
        return -1;
    }

    char chosen[256] = {0};
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "hidraw", 6) != 0) continue;
        int iface = -1;
        if (!hidraw_match(ent->d_name, pid, &iface)) continue;
        count++;
        if (verbose) {
            printf("  HID[%d]: %s bInterfaceNumber=%d\n", count - 1, ent->d_name, iface);
        }
        if (iface == 0 && chosen[0] == '\0') {
            snprintf(chosen, sizeof(chosen), "%s", ent->d_name);
        }
    }
    closedir(dir);

    if (verbose) {
        printf("Found %d HID interface(s) for 0x%04X:0x%04X:\n", count, XREAL_VID, pid);
    }

    if (chosen[0] == '\0') {
        if (count == 1) {
            /* Only one candidate: use it even if the interface number was unknown. */
            dir = opendir("/sys/class/hidraw");
            if (dir) {
                while ((ent = readdir(dir)) != NULL) {
                    if (strncmp(ent->d_name, "hidraw", 6) != 0) continue;
                    int iface = -1;
                    if (hidraw_match(ent->d_name, pid, &iface)) {
                        snprintf(chosen, sizeof(chosen), "%s", ent->d_name);
                        break;
                    }
                }
                closedir(dir);
            }
        }
    }
    if (chosen[0] == '\0') {
        fprintf(stderr, "[ERROR] No usable hidraw interface for 0x%04X:0x%04X "
                        "(interface 0). Check permissions.\n", XREAL_VID, pid);
        return -1;
    }

    char devpath[512];
    snprintf(devpath, sizeof(devpath), "/dev/%s", chosen);
    s->fd = open(devpath, O_RDWR | O_CLOEXEC);
    if (s->fd < 0) {
        fprintf(stderr, "[ERROR] Cannot open %s: %s\n", devpath, strerror(errno));
        fprintf(stderr, "[HINT] Install the udev rule or run with sudo.\n");
        return -1;
    }
    return 0;
}

static int hid_write_report(HidSession *s, const uint8_t pkt[PKT_SIZE]) {
    uint8_t buf[PKT_SIZE + 1];
    buf[0] = 0x00; /* hidraw wants the report ID (0 for unnumbered reports) */
    memcpy(buf + 1, pkt, PKT_SIZE);

    size_t off = 0;
    while (off < sizeof(buf)) {
        ssize_t n = write(s->fd, buf + off, sizeof(buf) - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "\n[ERROR] HID write failed: %s\n", strerror(errno));
            return -1;
        }
        if (n == 0) {
            fprintf(stderr, "\n[ERROR] HID write returned 0\n");
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int hid_read_report(HidSession *s, uint8_t out[PKT_SIZE], int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = s->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    int pr = poll(&pfd, 1, timeout_ms);
    if (pr == 0) return 0;
    if (pr < 0) {
        if (errno == EINTR) return 0;
        fprintf(stderr, "\n[ERROR] HID poll failed: %s\n", strerror(errno));
        return -1;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        fprintf(stderr, "\n[ERROR] HID device disconnected\n");
        return -1;
    }

    uint8_t buf[PKT_SIZE + 1];
    ssize_t n = read(s->fd, buf, sizeof(buf));
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) return 0;
        fprintf(stderr, "\n[ERROR] HID read failed: %s\n", strerror(errno));
        return -1;
    }
    if (n == 65 && buf[0] == 0x00) {
        memcpy(out, buf + 1, PKT_SIZE);
    } else if (n >= PKT_SIZE) {
        memcpy(out, buf, PKT_SIZE);
    } else {
        memset(out, 0, PKT_SIZE);
        memcpy(out, buf, (size_t)n);
    }
    return 1;
}

#endif

static int hid_wait_for_pid(HidSession *s, uint16_t pid, int initial_wait_ms, int timeout_ms) {
    printf("[WAIT] Waiting for USB 0x%04X:0x%04X (initial %dms, timeout %dms)...\n",
           XREAL_VID, pid, initial_wait_ms, timeout_ms);
    fflush(stdout);
    sleep_ms(initial_wait_ms);

    int elapsed = initial_wait_ms;
    while (elapsed <= timeout_ms) {
        if (hid_open_pid(s, pid, 1) == 0) {
            printf("[OK] Connected to 0x%04X:0x%04X after %dms\n", XREAL_VID, pid, elapsed);
            return 0;
        }
        sleep_ms(500);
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

    if (hid_write_report(s, pkt) != 0) {
        fprintf(stderr, "[ERROR] SetReport(msgId=0x%04X) failed\n", msgid);
        return -1;
    }

    double deadline = now_sec() + timeout_sec;
    for (;;) {
        double rem = deadline - now_sec();
        if (rem <= 0.0) break;
        int timeout_ms = (int)(rem * 1000.0);
        if (timeout_ms > 1000) timeout_ms = 1000;
        if (timeout_ms < 1) timeout_ms = 1;

        uint8_t reply[PKT_SIZE];
        int r = hid_read_report(s, reply, timeout_ms);
        if (r == 0) continue;
        if (r < 0) return -1;

        if (reply[0] != 0xFD) continue;
        uint16_t mid = rd_u16_le(reply + 15);
        if (mid != msgid) continue;

        uint16_t rlen = rd_u16_le(reply + 5);
        if (rlen < 18 || (size_t)(5 + rlen) > (size_t)PKT_SIZE) {
            fprintf(stderr, "\n[WARN] Bad reply length %u for msgId=0x%04X\n", rlen, mid);
            continue;
        }
        uint32_t wire_crc = rd_u32_le(reply + 1);
        uint32_t calc_crc = calc_ieee_crc32(reply + 5, rlen);
        if (wire_crc != calc_crc) {
            fprintf(stderr, "\n[WARN] Reply CRC mismatch for msgId=0x%04X (wire=0x%08X calc=0x%08X)\n",
                    mid, wire_crc, calc_crc);
            continue;
        }

        uint8_t status = reply[PAYLOAD_OFS];
        if (out_status) *out_status = status;

        int dlen = (int)rlen - (HDR_OVERHEAD + 1);
        if (dlen < 0) dlen = 0;
        if (PAYLOAD_OFS + 1 + dlen > PKT_SIZE) dlen = PKT_SIZE - (PAYLOAD_OFS + 1);

        if (out_data && out_data_len) {
            size_t n = ((size_t)dlen < *out_data_len) ? (size_t)dlen : *out_data_len;
            memcpy(out_data, reply + PAYLOAD_OFS + 1, n);
            *out_data_len = n;
        }
        return (int)status;
    }

    fprintf(stderr, "\n[ERROR] Timeout waiting for msgId=0x%04X (%.1fs)\n", msgid, timeout_sec);
    return -1;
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
    }
    fprintf(stderr, "[WARN] Live MCU version \"%s\" != expected \"%s\"!\n", after_mcu, fw->code_version);
    return 1;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --probe\n"
            "  %s --check <fw.bin>            (offline validation, no device access)\n"
            "  %s --dry-run <fw.bin>\n"
            "  %s --flash <fw.bin>\n"
            "  %s --restore [stock_mcu.bin]   (default: %s)\n",
            prog, prog, prog, prog, prog, DEFAULT_STOCK_FW_PATH);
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
    int check_only = 0;

    if (strcmp(argv[1], "--check") == 0 && argc == 3) {
        check_only = 1;
        fw_path = argv[2];
    } else if (strcmp(argv[1], "--dry-run") == 0 && argc == 3) {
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

    if (check_only) {
        free(fw.buf);
        return 0;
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
