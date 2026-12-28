// SPDX-License-Identifier: MIT
// Boot the packed image on emu8051 with the local openms213x peripheral model.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "emu8051.h"
#include "ms2130_model.h"
#define HID_OP_DBG_CODE 0xDCu /* src/usb_hid.c */

static struct ms2130_model m;
static struct em8051 cpu;
static uint8_t code[65536], upper[128];
static unsigned pos, command, reads;
static uint8_t trace[64];
static unsigned used, recording;
static const uint8_t id[] = {0x5e, 0x32, 0x13};
static uint8_t flash[512*1024];
static unsigned spi_addr;
static int write_enabled;

static uint8_t read_x(struct em8051 *c, uint16_t a) {
    return ms2130_xdata_read(&m, a);
}
static void write_x(struct em8051 *c, uint16_t a, uint8_t v) {
    ms2130_xdata_write(&m, a, v);
}
static uint8_t read_s(struct em8051 *c, uint8_t a) {
    return ms2130_sfr_read(&m, a, c->mSFR[a-128], c->mSFR[REG_IE]);
}
static void write_s(struct em8051 *c, uint8_t a) {
    uint8_t v = c->mSFR[a-128];
    // Synthetic SPI flash, instantaneous transfers and optional saved sectors.
    if (a == 0xa0) {
        if (v & 4) {
            if (recording && pos && used < sizeof trace) trace[used++] = 0;
            if (pos && command == 6) write_enabled = 1;
            if (pos && write_enabled && (command == 2 || command == 0x20)) {
                if (command == 0x20 && pos == 4)
                    memset(flash+(spi_addr & (sizeof flash-4096)),0xff,4096);
                write_enabled = 0;
            }
            pos = 0;
        }
    } else if (a == 0xc8) {
        c->mSFR[a-128] &= 0x7f;
    } else if (a == 0xc9) {
        if (recording && used < sizeof trace) trace[used++] = v;
        if (!pos) {
            command = v;
            if (v == 3) ++reads;
            spi_addr = 0;
        }
        c->mSFR[a-128] = command == 0x9f && pos && pos <= 3 ? id[pos-1] : 0xff;
        if ((command == 3 || command == 2 || command == 0x20) && pos) {
            if (pos <= 3) spi_addr = (spi_addr << 8) | v;
            else if (command == 3) c->mSFR[a-128] = flash[spi_addr++ % sizeof flash];
            else if (command == 2 && write_enabled) {
                flash[spi_addr % sizeof flash] &= v;
                spi_addr = (spi_addr & ~255u) | ((spi_addr+1) & 255u);
            }
        }
        if (command == 5) c->mSFR[a-128] = 0; // not busy
        ++pos;
        c->mSFR[0xc8-128] |= 0x80;
    } else ms2130_sfr_write(&m, a, v, c->mSFR[REG_IE]);
}

// After the boot scenario, invoke the linked driver with SDCC ABI arguments.
// A four-byte write at 0xfffe must split at both a page and a 64 KiB boundary.
static int check_write(unsigned fn, unsigned buf, unsigned len) {
    const uint8_t expected[] = {
        6,0, 2,0,0xff,0xfe,0x11,0x22,0, 5,0xff,0,
        6,0, 2,1,0,0,0x33,0x44,0, 5,0xff,0
    };
    reset(&cpu, false);
    cpu.mSFR[REG_SP] = 0x90;
    cpu.mSFR[REG_DPL] = 0xfe;
    cpu.mSFR[REG_DPH] = 0xff;
    m.xdata[buf] = 0;
    m.xdata[buf+1] = 0x1f;
    m.xdata[len] = 4;
    m.xdata[len+1] = 0;
    memcpy(m.xdata+0x1f00, "\x11\x22\x33\x44", 4);
    recording = 1;
    cpu.mPC = 0xff00;
    code[0xff00] = 0x12; // LCALL
    code[0xff01] = fn >> 8;
    code[0xff02] = fn;
    for (unsigned t=0; t<1000000 && cpu.mPC != 0xff03; t++) tick(&cpu);
    if (cpu.mPC != 0xff03 || used != sizeof expected || memcmp(trace,expected,used)) {
        fprintf(stderr,"SPI page split failed at PC=%04x, trace length %u\n",cpu.mPC,used);
        return 1;
    }
    puts("Simulated SPI page split at 0x10000 passed");
    return 0;
}

static unsigned poll_pc, native_begin, native_end;

static void require_test(int ok, const char *step) {
    if (ok) return;
    fprintf(stderr, "Firmware test failed at %04x: %s\n", cpu.mPC, step);
    exit(1);
}

static void step_cpu(void) {
    tick(&cpu);
}

// Call the linked Lucc decoder with the real SDCC register accessor.
static uint8_t run_decoder(unsigned fn) {
    require_test(fn >= native_begin && fn < native_end, "HDMI decoder outside LUCC");
    cpu.mPC = 0xff00;
    code[0xff00] = 0x12; // LCALL
    code[0xff01] = fn >> 8;
    code[0xff02] = fn;
    for (unsigned t=0;t<10000 && cpu.mPC != 0xff03;t++) step_cpu();
    require_test(cpu.mPC == 0xff03 && cpu.mSFR[REG_SP] == 0x90, "HDMI decoder return");
    return cpu.mSFR[REG_DPL];
}

static void test_hdmi(unsigned avi, unsigned range, unsigned dc, unsigned q, unsigned vic) {
    reset(&cpu, false);
    cpu.mSFR[REG_SP] = 0x90;
    // Fill unrelated bits to catch field extraction and byte order mistakes.
    memset(m.xdata+0xe3a0, 0xff, 8);
    for (unsigned y=0;y<4;y++) {
        for (unsigned quant=0;quant<4;quant++) {
            for (unsigned v=0;v<128;v++) {
                m.xdata[0xe3a4] = 0x9f | (y << 5);
                m.xdata[0xe3a6] = 0xf3 | (quant << 2);
                m.xdata[0xe3a7] = 0x80 | v;
                require_test(run_decoder(avi) == y && m.xdata[q] == quant && m.xdata[vic] == v,
                             "AVI colour space, quantization or VIC");
                unsigned full = quant == 2 || (quant != 1 && v <= 1);
                require_test(run_decoder(range) == full, "RGB range");
            }
        }
    }
    m.xdata[0xe3a0] = 0;
    m.xdata[0xe3a1] = 0xe0;
    require_test(run_decoder(avi) == 0 && m.xdata[q] == 255 && m.xdata[vic] == 0 &&
                 run_decoder(range) == 1, "DVI fallback after HDMI");
    for (unsigned mode=0;mode<16;mode++) {
        m.xdata[0xe0bf] = (mode << 4) | 15;
        unsigned expected = mode >= 5 && mode <= 7 ? mode-4 : 0;
        require_test(run_decoder(dc) == expected, "HDMI deep colour");
    }
    puts("HDMI 2048 AVI combinations, DVI fallback and 16 depth codes passed");
}

// LUCC names a file's static function ___lucc_tuN_name: match it by name.
static int same_symbol(const char *sym, const char *name) {
    if (!strcmp(sym,name)) return 1;
    if (strncmp(sym,"___lucc_tu",10)) return 0;
    sym += 10;
    while (*sym >= '0' && *sym <= '9') sym++;
    return !strcmp(sym,name);
}

// Run until the main loop reaches dest again, after dest has run. Starting at
// dest, the first step can take a timer interrupt instead, whose RETI lands on
// dest without having run it. Boot takes ~100 million instructions (video_init's
// real-time waits), and the settings test reboots.
static void advance(unsigned dest) {
    int ran = cpu.mPC != dest;
    for (unsigned t=0;t<400000000;t++) {
        unsigned from = cpu.mPC;
        step_cpu();
        if (from == dest && cpu.mPC > dest && cpu.mPC < dest + 8) ran = 1;
        if (ran && cpu.mPC == dest) return;
    }
    require_test(0, "timeout");
}

static void report(const uint8_t payload[8], int unused) {
    const uint8_t setup[] = {0x21,9,1,3,4,0,8,0};
    uint8_t empty[1];
    unsigned n = 0;
    require_test(ms2130_host_out(&m,0,setup,8), "SET_REPORT setup");
    advance(poll_pc);
    require_test(ms2130_host_out(&m,0,payload,8), "SET_REPORT data");
    advance(poll_pc);
    require_test(ms2130_inject_event(&m,0x20c2), "IN status request");
    advance(poll_pc);
    require_test(ms2130_host_in(&m,1,empty,sizeof empty,&n) && !n, "IN status");
    (void)unused;
    advance(poll_pc);
}

static void get_report(uint8_t data[8]) {
    const uint8_t setup[] = {0xa1,1,1,3,4,0,8,0};
    unsigned n = 0;
    require_test(ms2130_host_out(&m,0,setup,8), "GET_REPORT setup");
    advance(poll_pc);
    require_test(ms2130_host_in(&m,1,data,8,&n) && n == 8, "GET_REPORT data");
    advance(poll_pc);
    require_test(ms2130_inject_event(&m,0x20c0), "OUT status request");
    advance(poll_pc);
    require_test(ms2130_host_out(&m,0,NULL,0), "OUT status");
    advance(poll_pc);
}

// Page 12: settings state, slots used, latency and pillarbox as loaded at boot.
static uint8_t boot_settings[8];
static void settings_page(uint8_t reply[8]) {
    const uint8_t status[8] = {0xa1,12};
    report(status,0);
    get_report(reply);
    require_test(reply[0]==0xa1 && reply[1]==12 && reply[7]==id[2], "settings status");
}

// Every status page answers, and the flash read path returns the image.
static void test_hid(void) {
    const uint8_t read_page[8] = {0xf7,1,0,0,0,0,8,0}, get_page[8] = {0xf7};
    const uint8_t status[8] = {0xa1,4};
    uint8_t resp[8];
    report(status,0);
    get_report(resp);
    require_test(resp[0]==0xa1 && resp[1]==4, "status");
    unsigned pages = resp[3];
    for (unsigned page=0;page<pages;page++) {
        uint8_t query[8] = {0xa1,page};
        uint8_t reply[8];
        report(query,0);
        get_report(reply);
        require_test(reply[0]==0xa1 && reply[1]==page,"telemetry");
    }
    report(read_page,0);
    report(get_page,0);
    get_report(resp);
    require_test(!memcmp(resp,flash,8), "HID flash read");
    // The CODE read debug command, at an address whose XDATA differs.
    for (unsigned a=0x0100;a<0x0110;a+=5) {
        const uint8_t read_code[8] = {HID_OP_DBG_CODE,a>>8,a&255};
        report(read_code,0);
        get_report(resp);
        require_test(resp[0]==HID_OP_DBG_CODE && !memcmp(resp+3,code+a,5) &&
                     memcmp(resp+3,m.xdata+a,5), "HID CODE read");
    }
    printf("HID status pages 0..%u, flash read and CODE read passed\n", pages-1u);
}

// Exercise the actual USB HID path, including the SDCC -> LUCC ABI and
// the LUCC settings checksum helper. All writes are to the in-memory NOR.
static void test_edid(void) {
    uint8_t stage[8] = {0xa3,1,0,0x42};
    uint8_t apply[8] = {0xa3,3,2}, resp[8], table[256];
    report(stage,0);
    report(apply,0);
    get_report(resp);
    require_test(resp[2] == 4, "invalid EDID accepted");
    for (int i=0;i<256;i++) table[i] = (i*37 + 11) & 255;
    memcpy(table,"\0\xff\xff\xff\xff\xff\xff\0",8);
    table[126] = 1;
    for (int off=0;off<256;off+=5) {
        stage[2] = off;
        // The final packet must stop at byte 255 without wrapping to byte 0.
        for (int i=0;i<5;i++) stage[i+3] = off+i<256 ? table[off+i] : 0xcc;
        report(stage,0);
    }
    report(apply,0);
    get_report(resp);
    require_test(resp[0]==0xa3 && resp[1]==3 && resp[2]==0 && resp[4]==1, "EDID save");
    for (int off=0;off<256;off+=128) {
        uint8_t sum = 0;
        for (int i=0;i<127;i++) sum += table[off+i];
        table[off+127] = -sum;
    }
    require_test(!memcmp(m.xdata+0xf900,table,256), "live EDID RAM after upload");
    require_test(!memcmp(flash+0x11000,table,256), "saved EDID bytes and checksums");
    require_test(!memcmp(flash+0x11100,"EDID\x01",5), "saved EDID header");
    apply[2] = 3;
    report(apply,0);
    get_report(resp);
    require_test(resp[2]==0 && resp[4]==0, "EDID clear");
    for (int i=0;i<4096;i++) require_test(flash[0x11000+i]==255,"EDID sector erase");
    require_test(!m.unsupported && !m.overflow, "EDID model coverage");
    puts("HID EDID rejection, upload, checksum repair, save and clear passed");
}

static void power_cycle(void) {
    write_enabled = pos = reads = 0;
    ms2130_model_init(&m);
    m.clock_ready_scenario = m.transaction_scenario = 1;
    cpu.mCodeMem = code;
    cpu.mUpperData = upper;
    cpu.mExtData = m.xdata;
    cpu.mCodeMemMaxIdx = cpu.mExtDataMaxIdx = 65535;
    reset(&cpu, false);
    cpu.xread = read_x;
    cpu.xwrite = write_x;
    for (int a=0xd1;a<=0xde;a++) {
        cpu.sfrread[a-128] = read_s;
        cpu.sfrwrite[a-128] = write_s;
    }
    cpu.sfrwrite[0xa0-128] = cpu.sfrwrite[0xc8-128] = cpu.sfrwrite[0xc9-128] = write_s;
}

static uint16_t record_crc(const uint8_t *record) {
    uint16_t crc = 0xffff;
    for (int i=0;i<14;i++) {
        crc ^= (uint16_t)record[i] << 8;
        for (int bit=0;bit<8;bit++)
            crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
    }
    return crc;
}

static void write_setting(uint8_t key, uint8_t value) {
    const uint8_t cmd[8] = {0xa2,key,1,value};
    uint8_t reply[8];
    report(cmd,0);
    get_report(reply);
    require_test(reply[0]==0xa2 && reply[1]==key && reply[3]==1 && !reply[4], "setting write");
}

static void reboot(unsigned loop_end) {
    power_cycle();
    // Initialization itself calls usb_hid_poll. Wait for the real main loop.
    advance(loop_end);
    advance(poll_pc);
    settings_page(boot_settings);
}

static void test_settings(unsigned loop_end) {
    uint8_t *log = flash+0x10000;
    uint8_t reply[8];
    // A valid record followed by a newer record with an incorrect CRC at
    // slot 254. The invalid record consumes space but cannot replace defaults.
    memset(log,0xff,4096);
    log[0]=0x53; log[1]=1; log[2]=1; log[3]=0;
    uint16_t crc = record_crc(log);
    log[14]=crc; log[15]=crc>>8;
    memcpy(log+254*16,log,16);
    log[254*16+2]=0;
    reboot(loop_end);
    require_test(boot_settings[2]==2 && boot_settings[3]==255 &&
        !boot_settings[4] && boot_settings[5]==1 && !boot_settings[6], "bad CRC fallback");

    write_setting(0x81,0);
    write_setting(0x81,0); // idempotent, no erase
    settings_page(reply);
    require_test(!reply[3] && reply[4]==1 && !reply[5], "last slot or duplicate save");
    uint8_t *last = log+255*16;
    require_test(last[0]==0x53 && last[1]==1 && !last[2] && !last[3] &&
        record_crc(last)==(last[14]+256u*last[15]), "last slot CRC");

    write_setting(0x82,1);
    require_test(log[0]==0x53 && log[1]==1 && !log[2] && log[3]==1 &&
        record_crc(log)==(log[14]+256u*log[15]), "rollover CRC");
    for (int i=16;i<4096;i++) require_test(log[i]==255,"rollover sector erase");
    reboot(loop_end);
    require_test(boot_settings[3]==1 && !boot_settings[4] &&
        !boot_settings[5] && boot_settings[6]==1, "rollover persistence");
    write_setting(0xfe,1);
    settings_page(reply);
    require_test(reply[3]==2 && !reply[4] && reply[5]==255 && reply[6]==255,"settings reset");
    require_test(!m.unsupported && !m.overflow,"settings model coverage");
    puts("Settings CRC fallback, last slot, duplicate save, rollover, reboot and reset passed");
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) return 2;
    memset(flash, 0xff, sizeof flash);
    if (argc == 4) {
        FILE *backup = fopen(argv[3],"rb");
        if (!backup || fread(flash,1,sizeof flash,backup) != sizeof flash || fgetc(backup) != EOF) return 2;
        fclose(backup);
    }
    FILE *bin = fopen(argv[1], "rb"), *map = fopen(argv[2], "r");
    if (!bin || !map) return 2;
    // Replace just the image block in memory, preserving the settings and EDID.
    memset(flash,0xff,65536);
    size_t n = fread(flash,1,65536,bin);
    if (n < 53 || n > 0xfc00 + 52 || fgetc(bin) != EOF ||
        n != 52u + (flash[2] << 8) + flash[3]) return 2;
    fclose(bin);
    memcpy(code,flash+48,n-52);
    int has_edid = !memcmp(flash+0x11100,"EDID\x01",5);
    const char *names[] = {"_spi_flash_write_page", "_spi_flash_write_page_PARM_2",
        "_spi_flash_write_page_PARM_3", "_settings_dbg_jedec",
        "_main", "_spi_flash_init", "_settings_init", "_usb_hid_init", "_video_init", "_audio_init", "_edid_init", "_hdmirx_init",
        "_usb_hid_poll", "_hdmirx_poll", "_uvc_poll", "_nosig_poll", "_video_genlock_poll", "_edid_dbg_saved",
        "_hdmirx_read_avi", "_hdmirx_rgb_full_range", "_hdmirx_read_dc",
        "_hdmi_dbg_avi_q", "_hdmi_dbg_avi_vic", "s_LUCC", "l_LUCC"};
    enum { count = sizeof names / sizeof *names, avi = count-7, saved = avi-1, first_poll = saved-5 };
    unsigned addr[count] = {0}, value, edid_table = 0, edid_end = 0x10000, code_syms[8192], ncode = 0;
    char line[512], sym[128];
    while (fgets(line,sizeof line,map)) {
        if (sscanf(line,"C: %x %127s",&value,sym) == 2 && ncode < 8192) code_syms[ncode++] = value;
        if (sscanf(line,"%*[CD]: %x %127s",&value,sym) == 2 || sscanf(line," %x %127s",&value,sym) == 2) {
            for (int j=0;j<count;j++) if (same_symbol(sym,names[j])) addr[j]=value;
            if (same_symbol(sym,"_open_ms2130_edid")) edid_table = value;
        }
    }
    // The built-in EDID is stored without its padding: it ends where the next CODE symbol starts
    for (unsigned j=0;j<ncode;j++) if (code_syms[j] > edid_table && code_syms[j] < edid_end) edid_end = code_syms[j];
    // The HDMI decoders are static: LUCC may inline them, and then they have no address.
    int decoders = addr[avi] && addr[avi+1] && addr[avi+2];
    for (int j=0;j<count;j++)
        if (!addr[j] && !(j >= avi && j < avi+3)) { fprintf(stderr,"missing %s\n",names[j]); return 2; }

    poll_pc = addr[first_poll];
    native_begin = addr[count-2];
    native_end = native_begin + addr[count-1];
    require_test(native_end <= n-52 && addr[4] >= native_begin && addr[4] < native_end,
                 "invalid LUCC code range");
    printf("LUCC code: %u bytes at %04x..%04x\n", native_end-native_begin,native_begin,native_end-1);
    power_cycle();
    unsigned next = 4, loops = 0;
    for (unsigned t=0;t<400000000;t++) {   // boot alone takes ~100M: video_init waits in real time
        if (cpu.mPC >= n-52) break;
        if (cpu.mPC == addr[next]) {
            if (next == first_poll && !loops) {
                const uint8_t setup[] = {0x80, 6, 0, 1, 0, 0, 18, 0};
                if (!ms2130_host_out(&m, 0, setup, sizeof setup)) {
                    fprintf(stderr, "EP0 SETUP failed\n");
                    return 1;
                }
            }
            if (!loops) printf("%9u  %04x  %s\n",t,cpu.mPC,names[next]);
            if (++next == saved) {
                next = first_poll;
                ++loops;
            } else if (loops == 3 && next == first_poll+1) {
                printf("3 passes, SPI reads=%u, JEDEC=%02x%02x%02x, unsupported=%u, overflow=%u\n",
                    reads,m.xdata[addr[3]],m.xdata[addr[3]+1],m.xdata[addr[3]+2],m.unsupported,m.overflow);
                unsigned len = 0;
                uint8_t data[512];
                if (!ms2130_host_in(&m, 1, data, sizeof data, &len) || len != 18) {
                    fprintf(stderr,"EP0 IN failed, length=%u\n",len);
                    return 1;
                }
                printf("USB device descriptor %02x%02x:%02x%02x\n",data[9],data[8],data[11],data[10]);
                if (data[0] != 18 || data[1] != 1 || memcmp(data+8,"\x5f\x34\x30\x21",4)) return 1;
                printf("Saved EDID loaded: %u\n", m.xdata[addr[saved]]);
                if (reads != 257u + has_edid || m.xdata[addr[saved]] != has_edid || memcmp(m.xdata+addr[3],id,3) || m.overflow || m.unsupported) return 1;
                // Complete the descriptor status stage before submitting HID traffic.
                advance(poll_pc);
                require_test(ms2130_inject_event(&m,0x20c0), "descriptor status request");
                advance(poll_pc);
                require_test(ms2130_host_out(&m,0,NULL,0), "descriptor status");
                advance(poll_pc);
                if (has_edid)
                    require_test(!memcmp(m.xdata+0xf900,flash+0x11000,256), "boot EDID RAM");
                else if (edid_table) {
                    // The built-in EDID, read from CODE, padded with 0 to 256 bytes, with each block's checksum recomputed
                    uint8_t sum = 0;
                    unsigned len = edid_end - edid_table;
                    require_test(len > 128 && len < 256, "built-in EDID table length");
                    for (unsigned i=0;i<256;i++) {
                        uint8_t b = (i & 0x7f) == 0x7f ? (uint8_t)-sum : i < len ? code[edid_table+i] : 0;
                        require_test(m.xdata[0xf900+i] == b, "boot EDID RAM from the built-in table");
                        sum = (i & 0x7f) == 0x7f ? 0 : (uint8_t)(sum + b);
                    }
                    printf("Built-in EDID loaded from CODE (%u bytes stored)\n", len);
                }
                test_hid();
                test_edid();
                test_settings(addr[saved-1]);
                if (decoders) test_hdmi(addr[avi],addr[avi+1],addr[avi+2],addr[avi+3],addr[avi+4]);
                else puts("HDMI decoders inlined: their direct test skipped");
                return check_write(addr[0],addr[1],addr[2]);
            }
        }
        step_cpu();
    }
    fprintf(stderr,"Stopped at PC=%04x waiting for %s, SPI reads=%u\n",cpu.mPC,names[next],reads);
    return 1;
}
