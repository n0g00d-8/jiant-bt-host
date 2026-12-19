/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 Juan Ignacio Antonucci (Juan Jiant) */
/* (V10.12) MENU > SYSTEM > BLUETOOTH OFF / ON: Bluetooth LE MIDI, as a peripheral that advertises "JIANT FM-1" with the
 * BLE-MIDI service (phones and computers list it as a MIDI device); docs/BLE_FEASIBILITY.md stage 2. MIDI goes
 * (V10.13) both ways: what a central sends plays as USB-MIDI does (notes, CC, PC, bend, the clock and START / STOP,
 * no SysEx); MIDI OUT's messages (MENU > CONTROL > MIDI OUT: KEYS CLOCK ALL OFF) go to it too while it listens.
 *   OFF (the default)  the radio is never started
 *   ON                 started at once if the music is stopped (else "STOP FIRST", the row stays OFF), or at power-on
 *                      when ON was saved; the sound is quiet for the start (~0.3 s: the interrupts off while the radio
 *                      calibrates itself). Its value then reads ADV (advertising) or CONN (a central connected), with
 *                      the connections since power-on after it; MISSING (V10.7.10; was NO SEG): the Bluetooth segment at
 *                      0xEA000 is not this build's (the update loader writes it with the app: install the package
 *                      again; other flashing tools write the app alone), said as "FLASH PART MISSING", then
 *                      "REINSTALL: JIANT INSTALLER" (ui.c seg_missing; GEN, the songs' saving, USB HOST alike); the radio's
 *                      start-up returned unfinished: "BLUETOOTH FAILED TO START", OFF (no retry until the next power-on)
 *   OFF again          advertising stops and a link is closed; the radio stays set up (no second calibration)
 * The stack and the radio drivers live in the segment (firmware/bt/bt_seg.c, app.ld BTSEG), called through bt_hw.c only
 * after the segment's CRC-32 matched this build's.
 * Boot guard: a word in .noinit (bt_crumb) says the radio's start is running; a reset in it (a hang: the watchdog, or a
 * crash) leaves it set, and the next power-on turns BLUETOOTH OFF, saves that, and says so. A crash or a hang while it
 * ran (bt_crumb BT_RUN) does the same.
 * The settings bytes: favorites.factory[6][24..31] (TRIO's retired favourites row: never selectable, nothing reads
 * its stars; its presets were < 64, so bytes 8.. were always 0): [24] BT_MARK (else none: OFF, no address), [25] bit 0
 * ON, [26..31] the static random address (LSB first, generated once at the first start, top bits 11); (V10.14) [22] PROX's FAR,
 * [23] its NEAR (bt_prox_step). */
#define BT_ROW (&favorites.factory[6][24])
#define BT_MARK 0xB7u
enum { BTS_NONE, BT_RUN, BT_FAIL, BT_NOSEG };
enum { BT_CR_START = 0xB7570001u, BT_CR_RUN = 0xB7570002u };
static uint8_t bt_up;                                   /* BT_*: this power-on's radio */
static uint32_t bt_crumb __attribute__((section(".noinit.zbt")));   /* (after every other .noinit: none moves) */
#if FELUCCA_BT
static int bt_hw_start(uint8_t addr[6]);                /* bt_hw.c: 0 started, 1 the radio's start-up failed, 2 no segment */
static void bt_hw_enable(int on);
static uint32_t bt_hw_status(void);
static uint32_t bt_hw_rssi(uint16_t *w, uint32_t *rd);   /* (bt-host) always 0: the segment's ring is gone */
static uint32_t bt_hw_rxdiag(void);                      /* (bt-host) always 0 */
static void bt_hw_poll(void);                            /* (bt-host) HOST: the scan's reports, the table's age */
static uint32_t bt_hw_count(void);                       /* BLE-MIDI devices listed */
static uint32_t bt_hw_dev(uint32_t i, char *name, uint32_t *bars);
static uint32_t bt_hw_go(uint32_t i);                    /* connect to listed device i as the central */
static void bt_hw_cancel(void);
static uint32_t bt_hw_cstate(void);                      /* [1:0] IDLE/CONNECTING/SETUP/READY, [7:4] fail, [15:8] code */
static uint32_t bt_hw_host_n(void);                      /* (debug 2026-12-19) the scan table's listed count */
/* (V10.13) code and constants of the app's own that live in the segment (app.ld .bt: flash 0xEA000, outside the full
 * app slot), cold and never needed by the sound: read or called only once bt_hw_seg() said the segment is this build's
 * (its CRC-32 covers them), or from the segment itself; without it they are missing (MENU > ABOUT's credits), never
 * read */
/* (BTAPP_RO / BTAPP_FN and bt_hw_seg's prototype: core.h, V10.60) */
#else
static int bt_hw_start(uint8_t addr[6]) { (void)addr; return 2; }   /* (the host, the emulator: no radio) */
static void bt_hw_enable(int on) { (void)on; }
static uint32_t bt_hw_status(void) { return 0; }
static uint32_t bt_hw_rssi(uint16_t *w, uint32_t *rd) { (void)w, (void)rd; return 0; }
static uint32_t bt_hw_rxdiag(void) { return 0; }
static void bt_hw_poll(void) { }
static uint32_t bt_hw_go(uint32_t i) { (void)i; return 0; }
static void bt_hw_cancel(void) { }
static uint32_t bt_hw_cstate(void) { return 0; }
static uint32_t bt_hw_host_n(void) { return 0; }
#endif
#if FELUCCA_BT
/* (V10.13) a BLE-MIDI message received (bt_seg.c ble_app_midi_in: channel messages, the clock, START CONTINUE STOP) into
 * the MIDI input ring as USB's (source 1: CLK USB follows its clock; LEARN, ROUT, MIDI MAP alike). The BLE interrupts
 * (priority 2) are preempted by TIMER5, the ring's other producer (USB, TRS): the interrupts off around it (core 1 takes
 * none). In the segment: only its interrupts call it */
BTAPP_FN void bt_midi_rx(uint32_t pkt)
{
    uint32_t ie = fm1_icfg() & 0x200u;
    fm1_irq_off();
    midi_enqueue(pkt, 1u);                              /* (full: midi_in_overflow, every note let go, as USB / TRS) */
    if (ie)
        fm1_irq_on();
}
#endif
/* (bt-host 2026-12-20) 0 OFF, 3 HOST: [25] bit 2 HOST (the FM-1 as the central: it scans for BLE-MIDI devices and
 * connects to one). ADV mode (bit 0, the old ON) is gone with the device's peripheral role (FELUCCA_BLE_PERIPH 0):
 * an old saved ON reads as OFF. (V10.35) 2 AIR is gone: its PROX left the segment, the room pays for HOST */
static __attribute__((noinline)) uint32_t bt_get(void)
{
    if (BT_ROW[0] != BT_MARK)
        return 0;
    return BT_ROW[1] & 4u ? 3u : 0u;
}
static void bt_set(uint32_t on)
{
    uint8_t *r = BT_ROW;
    if (r[0] != BT_MARK) {
        memset(r, 0, 8);
        r[0] = BT_MARK;
    }
    r[1] = (uint8_t)((r[1] & ~7u) | (on >= 2u ? 4u : on ? 1u : 0u));   /* (bt-host) the menu's third value is HOST */
}
static void bt_start(void)
{
    int rc;
    if (bt_up == BT_RUN) {
        bt_hw_enable((int)bt_get());
        bt_crumb = BT_CR_RUN;
        return;
    }
    if (bt_up)                                          /* (failed or missing this power-on: not again) */
        return;
    bt_crumb = BT_CR_START;
    rc = bt_hw_start(BT_ROW + 2);
    bt_crumb = rc ? 0u : BT_CR_RUN;
    if (!rc && bt_get() >= 2u)
        bt_hw_enable((int)bt_get());                    /* AIR (V10.35) / HOST (bt-host): the scanner at once */
    bt_up = (uint8_t)(rc == 2 ? BT_NOSEG : rc ? BT_FAIL : BT_RUN);
    if (rc == 2)
        seg_missing();                                  /* (V10.7.10: what to do, not NO SEG alone) */
    if (rc == 1) {                                      /* (the start-up returned unfinished: OFF, not again at power-on) */
        bt_set(0);
        ui_message("BLUETOOTH FAILED TO START");
    }
    settings_save();                                    /* (the address, made at the first start) */
}
static void bt_put(uint32_t v)
{
    if (v && song.playing) {
        ui_message("STOP FIRST");
        return;
    }
    bt_set(v ? 3u : 0u);                              /* menu step (0 OFF, 1 HOST) to the row value */
    if (v && bt_up == BT_NOSEG)
        seg_missing();                                  /* (V10.7.10: turned on again, the segment still missing) */
    if (v)
        bt_start();
    else if (bt_up == BT_RUN) {
        bt_hw_enable(0);
        bt_crumb = 0;
    }
}
static char bt_val[12];
static const char *bt_vname(uint32_t v)
{
    uint32_t st = bt_hw_status(), n = st >> 8 & 255u;
    if (!v)
        return "OFF";
    if (bt_up != BT_RUN)
        return bt_up == BT_NOSEG ? "MISSING" : bt_up == BT_FAIL ? "FAILED" : "ON";   /* (V10.7.10: was NO SEG; REINSTALL
                                                         * is wider than a card's value, 54 px of 49) */
    if (v) {                                              /* (bt-host) the menu's step 1 is HOST: SCAN, a link coming
                                                         * up, CONN, or the last failure: E + the fail nibble */
        uint32_t c = bt_hw_cstate(), s = c & 3u, f = c >> 4 & 15u, a = c >> 24 & 255u;
        str_cpy(bt_val, s == 3u ? "CONN" : s ? "LINK" : "SCAN", sizeof bt_val);
        if (!s) {                                          /* (debug 2026-12-19) SCAN1a3: 1 BLE-MIDI device listed,
                                                         * 3 connects started, none failed. !X the last failure: 1 LOST,
                                                         * 2 NO_MIDI, 3 PAIRING, 4 AUTH, 5 GATT, 6 NEED_MITM, 7 KEY,
                                                         * 8 NEED_PAIR (ble.h BLE_CF_*) */
            fmt_cat(bt_val, (int32_t)bt_hw_host_n());
            if (f) {
                str_cat(bt_val, "!", 2);
                fmt_cat(bt_val, (int32_t)f);
            } else {
                str_cat(bt_val, "a", 2);
                fmt_cat(bt_val, (int32_t)a);
            }
        }
        return bt_val;
    }
    (void)st;
    (void)n;
    return "OFF";                                        /* (BLE_PERIPH off: the ADV / CONN-as-slave names are gone) */
}
/* power-on (fm1_main, after the splash: the last run's crash or hang known, boot_clean): the guard, then the saved ON
 * starts from bt_tick */
static void bt_boot(uint32_t clean)
{
    bt_hw_seg();                                        /* (V10.13) the segment checked here, the music stopped: the plain
                                                         * window's set-up has the interrupts off a moment (ABOUT's texts
                                                         * there) */
    if (bt_crumb == BT_CR_START || (bt_crumb == BT_CR_RUN && !clean)) {
        if (bt_get()) {
            bt_set(0);
            settings_save();
        }
        ui_message(bt_crumb == BT_CR_START ? "BLUETOOTH OFF: START FAILED" : "BLUETOOTH OFF AFTER A CRASH");
    }
    bt_crumb = 0;
}
/* (bt-host) HOST's policy, cold: runs only while the radio runs (bt_up BT_RUN: the segment checked from bt_start).
 * Scan, and connect to the BLE-MIDI device listed first; a device given up on or lost: try the next one of the list
 * 3 s later, the scan re-armed when the last attempt is over. READY: the link runs on its own (ble_midi_ready, the
 * MIDI path as ADV's). Plain app code now: PROX's code left its room in the image (bt_hw.c guards every call) */
static struct { uint32_t t_try; uint8_t pick; } bh;
static void bt_host_tick(void)
{
    uint32_t c = bt_hw_cstate(), s = c & 3u;
    bt_hw_poll();                                       /* the scan's reports into the table, the table's age */
    if (s == 3u) {                                      /* READY: nothing to do until it is gone */
        bh.pick = 0;
        return;
    }
    if (s == 1u || s == 2u) {                           /* CONNECTING / SETUP: give up after 10 s (a peer that stops
                                                         * mid-handshake: its LL timeout is up to 32 s) */
        if (fm1_ms - bh.t_try > 10000u)
            bt_hw_cancel();
        return;
    }
    if (fm1_ms - bh.t_try < 3000u)
        return;
    bh.t_try = fm1_ms;
    if (c >> 4 & 15u)                                   /* the last attempt failed (NEED_PAIR, GATT, LOST ..):
                                                         * the next one of the list */
        bh.pick = (uint8_t)(bh.pick + 1u);
    if (!bt_hw_go(bh.pick))
    {
        bh.pick = 0;                                    /* (fix 2026-12-19) pick ran past the list's end and never
                                                         * came back: one failure bricked HOST's connects forever —
                                                         * back to the top, the scan again */
        bt_hw_enable(3);                                /* nothing listed / not now: the scan again, from the top */
    }
}
static void bt_tick(void)                               /* main loop: the saved ON, once the music is stopped */
{
    if (!bt_up && bt_get() && !song.playing && fm1_ms > 3000u)
        bt_start();
    if (bt_up == BT_RUN && bt_get() == 3u)
        bt_host_tick();                                 /* (bt-host) PROX's tick is gone with its RSSI ring */
}