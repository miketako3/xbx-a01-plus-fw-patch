/*
 * xbx_shift_diag.c — macOS IOKit USB-HID shift telemetry & live diagnostic tool
 * for XREAL xbx a01+ (helen_pro / P1012010, VID 0x3318 PID 0x0442).
 *
 * Uses built-in MCU commands CMD 0x0096 (GET_SHIFT_DEBUG) and CMD 0x0097 (SET_SHIFT_DEBUG)
 * to capture 120Hz "ZDF0" shift telemetry packets (on HID interface 2), pause/resume
 * per-frame shift updates without flashing, or switch live modes (0..6) on sync-1px builds.
 *
 * Usage:
 *   ./build/xbx_shift_diag [seconds]   # Capture ZDF0 frames for N seconds (0.5..10.0) and resume
 *   ./build/xbx_shift_diag --pause     # Pause per-frame shift updates (CMD 0x0097 = 1)
 *   ./build/xbx_shift_diag --resume    # Resume normal shift updates   (CMD 0x0097 = 0)
 *   ./build/xbx_shift_diag --mode <n>  # Send raw CMD 0x0097 = <n> (0..6 on sync-1px builds)
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XREAL_VID        0x3318
#define HELEN_PRO_KERNEL 0x0442
#define PKT_SIZE         64
#define PAYLOAD_OFS      22
#define HDR_OVERHEAD     17

static uint32_t g_crc[256];
static void init_crc(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc[i] = c;
    }
}
static uint32_t crc32(const uint8_t *d, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = g_crc[(c ^ d[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int16_t  rdi16(const uint8_t *p) { return (int16_t)rd16(p); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

typedef struct {
    int iface;
    IOHIDDeviceRef dev;
    uint8_t in_buf[PKT_SIZE];
} IfaceSlot;

typedef struct {
    IOHIDManagerRef mgr;
    IfaceSlot slots[4];
    int nslots;
    IfaceSlot *ctrl;
    uint8_t reply[PKT_SIZE];
    volatile int got_reply;
    uint16_t expect_msgid;
    int collecting;
    int zd_count;
    int other_count[4];
    uint8_t samples[256][PKT_SIZE];
} DiagCtx;

static int get_iface_num(IOHIDDeviceRef dev) {
    io_service_t svc = IOHIDDeviceGetService(dev);
    io_registry_entry_t cur = svc;
    int num = -1;
    for (int d = 0; d < 5 && cur; d++) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(cur, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
        if (p) {
            if (CFGetTypeID(p) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)p, kCFNumberIntType, &num);
            CFRelease(p);
            break;
        }
        io_registry_entry_t par = 0;
        if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &par) != KERN_SUCCESS) break;
        if (cur != svc) IOObjectRelease(cur);
        cur = par;
    }
    if (cur && cur != svc) IOObjectRelease(cur);
    return num;
}

static void on_report(void *ctx, IOReturn res, void *sender, IOHIDReportType type,
                      uint32_t rid, uint8_t *rep, CFIndex len) {
    (void)res; (void)type; (void)rid;
    DiagCtx *c = (DiagCtx *)ctx;
    int ifc = -1;
    for (int i = 0; i < c->nslots; i++) {
        if (c->slots[i].dev == (IOHIDDeviceRef)sender) { ifc = c->slots[i].iface; break; }
    }
    if (len >= 4 && rep[0] == 'Z' && rep[1] == 'D' && rep[2] == 'F' && rep[3] == '0') {
        if (c->collecting && c->zd_count < 256) {
            memcpy(c->samples[c->zd_count++], rep, (size_t)(len > PKT_SIZE ? PKT_SIZE : len));
        }
        return;
    }
    if (c->collecting && ifc >= 0 && ifc < 4) {
        c->other_count[ifc]++;
    }
    if (len >= 22 && rep[0] == 0xFD) {
        uint16_t mid = rd16(rep + 15);
        if (mid == c->expect_msgid) {
            uint16_t rlen = rd16(rep + 5);
            if (rlen >= 18 && (size_t)(5 + rlen) <= (size_t)len && rd32(rep + 1) == crc32(rep + 5, rlen)) {
                memcpy(c->reply, rep, (size_t)(len > PKT_SIZE ? PKT_SIZE : len));
                c->got_reply = 1;
                CFRunLoopStop(CFRunLoopGetCurrent());
            }
        }
    }
}

static int send_cmd(DiagCtx *c, uint16_t mid, const uint8_t *pl, size_t plen, uint8_t *out, size_t *olen) {
    uint8_t pkt[PKT_SIZE] = {0};
    uint16_t lf = (uint16_t)(HDR_OVERHEAD + plen);
    pkt[0] = 0xFD; pkt[5] = (uint8_t)(lf & 0xFF); pkt[6] = (uint8_t)(lf >> 8);
    pkt[15] = (uint8_t)(mid & 0xFF); pkt[16] = (uint8_t)(mid >> 8);
    if (pl && plen) memcpy(pkt + PAYLOAD_OFS, pl, plen);
    uint32_t cr = crc32(pkt + 5, lf);
    pkt[1] = (uint8_t)(cr & 0xFF); pkt[2] = (uint8_t)((cr >> 8) & 0xFF);
    pkt[3] = (uint8_t)((cr >> 16) & 0xFF); pkt[4] = (uint8_t)((cr >> 24) & 0xFF);
    c->got_reply = 0; c->expect_msgid = mid;
    if (IOHIDDeviceSetReport(c->ctrl->dev, kIOHIDReportTypeOutput, 0, pkt, PKT_SIZE) != kIOReturnSuccess) return -1;
    CFAbsoluteTime dl = CFAbsoluteTimeGetCurrent() + 2.0;
    while (!c->got_reply && CFAbsoluteTimeGetCurrent() < dl) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
    }
    if (!c->got_reply) return -1;
    uint16_t rlen = rd16(c->reply + 5);
    int dlen = (int)rlen - (HDR_OVERHEAD + 1);
    if (dlen < 0) dlen = 0;
    if (out && olen) {
        size_t n = (size_t)dlen < *olen ? (size_t)dlen : *olen;
        memcpy(out, c->reply + PAYLOAD_OFS + 1, n);
        *olen = n;
    }
    return c->reply[PAYLOAD_OFS];
}

int main(int argc, char **argv) {
    int mode_pause = 0, mode_resume = 0, set_mode = -1;
    double dur = 2.0;
    if (argc >= 2) {
        if (strcmp(argv[1], "--pause") == 0) { mode_pause = 1; dur = 1.0; }
        else if (strcmp(argv[1], "--resume") == 0) { mode_resume = 1; }
        else if (strcmp(argv[1], "--mode") == 0 && argc >= 3) { set_mode = atoi(argv[2]); }
        else if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
            printf("Usage: %s [seconds | --pause | --resume | --mode <0..6>]\n", argv[0]);
            return 0;
        } else {
            dur = atof(argv[1]);
            if (dur < 0.5) dur = 0.5;
            if (dur > 10.0) dur = 10.0;
        }
    }

    init_crc();
    DiagCtx c;
    memset(&c, 0, sizeof(c));
    c.mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    CFMutableDictionaryRef m = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int v = XREAL_VID, p = HELEN_PRO_KERNEL;
    CFNumberRef vn = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &v);
    CFNumberRef pn = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &p);
    CFDictionarySetValue(m, CFSTR(kIOHIDVendorIDKey), vn);
    CFDictionarySetValue(m, CFSTR(kIOHIDProductIDKey), pn);
    IOHIDManagerSetDeviceMatching(c.mgr, m);
    CFRelease(vn); CFRelease(pn); CFRelease(m);
    IOHIDManagerOpen(c.mgr, kIOHIDOptionsTypeNone);

    CFSetRef ds = IOHIDManagerCopyDevices(c.mgr);
    if (!ds || CFSetGetCount(ds) == 0) {
        printf("[ERR] No xbx a01+ (0x3318:0x0442) found\n");
        return 1;
    }
    CFIndex cnt = CFSetGetCount(ds);
    IOHIDDeviceRef arr[8];
    CFSetGetValues(ds, (const void **)arr);
    for (CFIndex i = 0; i < cnt && c.nslots < 4; i++) {
        int ifc = get_iface_num(arr[i]);
        if (IOHIDDeviceOpen(arr[i], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            IfaceSlot *sl = &c.slots[c.nslots++];
            sl->iface = ifc; sl->dev = arr[i];
            IOHIDDeviceRegisterInputReportCallback(sl->dev, sl->in_buf, PKT_SIZE, on_report, &c);
            IOHIDDeviceScheduleWithRunLoop(sl->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
            if (ifc == 0) c.ctrl = sl;
        }
    }
    CFRelease(ds);
    if (!c.ctrl) { printf("[ERR] Could not open HID control interface 0\n"); return 1; }

    uint8_t buf[64]; size_t blen = sizeof(buf);
    if (send_cmd(&c, 0x0026, NULL, 0, buf, &blen) == 0) {
        buf[blen < 63 ? blen : 63] = 0;
        printf("MCU: %s\n", (char *)buf);
    }
    blen = sizeof(buf);
    if (send_cmd(&c, 0x008D, NULL, 0, buf, &blen) == 0 && blen >= 1) {
        printf("GET_FOLLOW_STAB (0x008D): %u\n", buf[0]);
    }
    blen = sizeof(buf);
    if (send_cmd(&c, 0x0096, NULL, 0, buf, &blen) == 0 && blen >= 1) {
        printf("GET_SHIFT_DEBUG (0x0096): %u\n", buf[0]);
    }

    uint8_t on = 1, off = 0;
    if (set_mode >= 0) {
        uint8_t mv = (uint8_t)set_mode;
        int rc = send_cmd(&c, 0x0097, &mv, 1, NULL, NULL);
        printf("SET_SHIFT_DEBUG(%u) rc=%d\n", mv, rc);
    } else if (mode_resume) {
        int rc = send_cmd(&c, 0x0097, &off, 1, NULL, NULL);
        printf("SET_SHIFT_DEBUG(0) rc=%d — shift updates RESUMED\n", rc);
    } else {
        c.collecting = 1;
        int rc = send_cmd(&c, 0x0097, &on, 1, NULL, NULL);
        printf("SET_SHIFT_DEBUG(1) rc=%d — shift updates PAUSED & capturing ZDF0 for %.1fs...\n", rc, dur);
        fflush(stdout);
        CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + dur;
        while (CFAbsoluteTimeGetCurrent() < end) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
        }
        c.collecting = 0;
        if (mode_pause) {
            printf("Leaving shift updates PAUSED (run --resume to restore). collected %d ZDF0 frames\n", c.zd_count);
        } else {
            int rc2 = send_cmd(&c, 0x0097, &off, 1, NULL, NULL);
            printf("SET_SHIFT_DEBUG(0) rc=%d — RESUMED. collected %d ZDF0 frames\n", rc2, c.zd_count);
        }
    }

    int min_lx = 9999, max_lx = -9999, min_ly = 9999, max_ly = -9999;
    int min_rx = 9999, max_rx = -9999, min_ry = 9999, max_ry = -9999;
    int lx_chg = 0, ly_chg = 0, px_chg = 0, prev_lx = 0, prev_ly = 0, prev_px = 0;
    for (int i = 0; i < c.zd_count; i++) {
        uint8_t *s = c.samples[i];
        uint32_t seq = rd32(s + 8);
        uint64_t t_now = rd64(s + 12);
        uint64_t t_vs  = rd64(s + 20);
        uint64_t rem   = rd64(s + 28);
        int lx = s[36] ? (int)rd16(s + 37) : -(int)rd16(s + 37);
        int ly = s[39] ? (int)rd16(s + 40) : -(int)rd16(s + 40);
        int lsy = rd16(s + 42), lpx = rdi16(s + 44);
        int rx = s[46] ? (int)rd16(s + 47) : -(int)rd16(s + 47);
        int ry = s[49] ? (int)rd16(s + 50) : -(int)rd16(s + 50);
        if (lx < min_lx) min_lx = lx; if (lx > max_lx) max_lx = lx;
        if (ly < min_ly) min_ly = ly; if (ly > max_ly) max_ly = ly;
        if (rx < min_rx) min_rx = rx; if (rx > max_rx) max_rx = rx;
        if (ry < min_ry) min_ry = ry; if (ry > max_ry) max_ry = ry;
        if (i > 0) {
            if (lx != prev_lx) lx_chg++;
            if (ly != prev_ly) ly_chg++;
            if (lpx != prev_px) px_chg++;
        }
        prev_lx = lx; prev_ly = ly; prev_px = lpx;
        if (i < 20) {
            printf("  [%3d] seq=%u rem=%.2fms | L:(x=%+3d y=%+3d seeyaY=%2d px=%+2d) R:(x=%+3d y=%+3d) dt=%lldus\n",
                   i, seq, (double)rem / 1e6, lx, ly, lsy, lpx, rx, ry, (long long)(t_vs - t_now) / 1000);
        }
    }
    if (c.zd_count > 0) {
        printf("Summary (%d frames): L_X=[%d..%d] L_Y=[%d..%d] R_X=[%d..%d] R_Y=[%d..%d] | changes: lx=%d ly=%d px_odd=%d\n",
               c.zd_count, min_lx, max_lx, min_ly, max_ly, min_rx, max_rx, min_ry, max_ry, lx_chg, ly_chg, px_chg);
    }

    for (int i = 0; i < c.nslots; i++) {
        IOHIDDeviceUnscheduleFromRunLoop(c.slots[i].dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        IOHIDDeviceClose(c.slots[i].dev, kIOHIDOptionsTypeNone);
    }
    IOHIDManagerClose(c.mgr, kIOHIDOptionsTypeNone);
    CFRelease(c.mgr);
    return 0;
}
