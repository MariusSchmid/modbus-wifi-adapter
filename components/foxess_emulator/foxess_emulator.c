#include "foxess_emulator.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "foxess_emu";

/* ------------------------------------------------------------------------- */
/* Sparse register file (blocks of 128 registers, allocated on first use)    */
/* ------------------------------------------------------------------------- */

#define EMU_BLOCK_REGS 128
#define EMU_MAX_BLOCKS 24

typedef struct {
    uint16_t base;
    uint16_t *regs;
} emu_block_t;

static emu_block_t s_blocks[EMU_MAX_BLOCKS];
static int s_block_count;
static int64_t s_last_tick_us;
static uint32_t s_pv_energy_wh;   /* today's PV generation, Wh */
static uint32_t s_total_energy_wh; /* lifetime PV generation, Wh */
static bool s_ready;

static emu_block_t *find_block(uint16_t addr, bool create)
{
    uint16_t base = (uint16_t)(addr & ~(EMU_BLOCK_REGS - 1));
    for (int i = 0; i < s_block_count; i++) {
        if (s_blocks[i].base == base) {
            return &s_blocks[i];
        }
    }
    if (!create || s_block_count >= EMU_MAX_BLOCKS) {
        return NULL;
    }
    uint16_t *regs = calloc(EMU_BLOCK_REGS, sizeof(uint16_t));
    if (regs == NULL) {
        return NULL;
    }
    emu_block_t *b = &s_blocks[s_block_count++];
    b->base = base;
    b->regs = regs;
    return b;
}

static void reg_set(uint16_t addr, uint16_t value)
{
    emu_block_t *b = find_block(addr, true);
    if (b != NULL) {
        b->regs[addr - b->base] = value;
    }
}

static uint16_t reg_get(uint16_t addr)
{
    emu_block_t *b = find_block(addr, false);
    return (b != NULL) ? b->regs[addr - b->base] : 0;
}

/* 16-bit signed value into a register */
static void reg_set_i(int32_t addr, int value)
{
    reg_set((uint16_t)addr, (uint16_t)(int16_t)value);
}

/* 32-bit value as two registers, high word first (big-endian Modbus order) */
static void reg_set_u32(uint16_t addr, uint32_t value)
{
    reg_set(addr, (uint16_t)(value >> 16));
    reg_set((uint16_t)(addr + 1), (uint16_t)(value & 0xFFFF));
}

static void reg_set_i32(uint16_t addr, int32_t value)
{
    reg_set_u32(addr, (uint32_t)value);
}

/* ASCII string, one character per register, padded with spaces to len registers */
static void reg_set_str(uint16_t addr, const char *str, size_t len, char pad)
{
    size_t slen = strlen(str);
    for (size_t i = 0; i < len; i++) {
        reg_set((uint16_t)(addr + i), (uint16_t)(unsigned char)((i < slen) ? str[i] : pad));
    }
}

/* ------------------------------------------------------------------------- */
/* Register map (FoxESS Modbus definition, register addresses in decimal)    */
/* ------------------------------------------------------------------------- */

static void populate_static(void)
{
    /* Model name used by foxess_modbus autodetect (FC3, 30000..30015).
     * H3 profiles use one ASCII character per register and start with a space. */
    reg_set_str(30000, " H3-10.0-E", 16, ' ');

    /* Identity / rating block */
    reg_set_u32(39000, 0x01050300);          /* Protocol version V1.05.03.00 (U32) */
    reg_set_str(39002, "H3-10.0-E", 16, ' '); /* Model name (FC3 copy for clients that read it here) */
    reg_set_str(39018, "FOXEMU0000000001", 16, '\0'); /* Serial number */
    reg_set_str(39034, "PN-EMU-10.0-E", 16, '\0');    /* Part number */
    reg_set(39050, 1);                        /* Model ID */
    reg_set(39051, 2);                        /* Number of strings / PV inputs */
    reg_set(39052, 2);                        /* Number of MPPTs */
    reg_set_i32(39053, 10000);                /* Rated power Pn, 0.001 kW -> 10.000 kW */
    reg_set_i32(39055, 10000);                /* Pmax */
    reg_set_i32(39057, 10000);                /* Smax */
    reg_set_i32(39059, 5000);                 /* Qmax export */
    reg_set_i32(39061, 5000);                 /* Qmax import */
    reg_set(39063, 0x0004);                   /* Status 1: bit2 = Operation */
    reg_set_u32(39065, 0);                    /* Status 3: on-grid */
    reg_set(39067, 0);                        /* Alarm 1 */
    reg_set(39068, 0);                        /* Alarm 2 */
    reg_set(39069, 0);                        /* Alarm 3 */

    /* Static PV string data (the live part is refreshed in update_live) */
    reg_set_i(39070, 3800);                   /* PV1 voltage, 0.1 V -> 380.0 V */
    reg_set_i(39071, 658);                    /* PV1 current, 0.01 A -> 6.58 A */
    reg_set_i(39072, 3500);                   /* PV2 voltage */
    reg_set_i(39073, 286);                    /* PV2 current */
    reg_set_i(39074, 0);
    reg_set_i(39075, 0);
    reg_set_i(39076, 0);
    reg_set_i(39077, 0);

    /* Grid */
    reg_set_i(39123, 2300);                   /* Grid R voltage, 0.1 V */
    reg_set_i(39124, 2300);                   /* Grid S */
    reg_set_i(39125, 2300);                   /* Grid T */
    reg_set_i(39138, 1000);                   /* Power factor, 0.001 -> 1.000 */
    reg_set_i(39139, 5000);                   /* Grid frequency, 0.01 Hz -> 50.00 Hz */
    reg_set_i(39141, 350);                    /* Internal temperature, 0.1 C -> 35.0 C */
    reg_set_i(39201, 2300);                   /* EPS R voltage */
    reg_set_i(39202, 2300);                   /* EPS S voltage */
    reg_set_i(39203, 2300);                   /* EPS T voltage */
    reg_set_i(39218, 5000);                   /* EPS frequency */
    reg_set_i(39272, 5000);                   /* INV frequency R */
    reg_set_i(39273, 5000);
    reg_set_i(39274, 5000);

    /* Battery / BMS block (31000 range, used by foxess_modbus H3 profiles) */
    reg_set_i(31023, 295);                    /* Battery temperature, 0.1 C -> 29.5 C */
    reg_set_i(31024, 760);                    /* Battery SoC, 0.1 % -> 76.0 % */
    reg_set_i(31034, 520);                    /* Battery voltage, 0.1 V -> 52.0 V */
    reg_set_i(31035, 1540);                   /* Battery current, 0.01 A -> 15.40 A */
    reg_set_i(31037, 295);                    /* Battery temperature */
    reg_set_i(31038, 760);                    /* Battery SoC */
    reg_set_i(31090, 980);                    /* Battery SoH, 0.1 % -> 98.0 % */
    reg_set_i(31102, 270);                    /* BMS cell temp high, 0.1 C */
    reg_set_i(31103, 265);                    /* BMS cell temp low */
    reg_set(31134, 3350);                     /* BMS cell mV high */
    reg_set(31135, 3320);                     /* BMS cell mV low */
    reg_set_i(31123, 950);                    /* BMS kWh remaining, 0.01 kWh -> 9.50 kWh */

    /* Settings block defaults so read-back of common settings is sane */
    reg_set_i(46611, 10);                     /* Minimum SoC OnGrid, % */
}

/* Refresh the "live" measurements once per second. */
static void update_live(void)
{
    int64_t now = esp_timer_get_time();
    if (s_last_tick_us == 0) {
        s_last_tick_us = now;
    }
    int64_t elapsed_us = now - s_last_tick_us;
    if (elapsed_us < 1000000) {
        return;
    }
    uint32_t seconds = (uint32_t)(elapsed_us / 1000000);
    s_last_tick_us += (int64_t)seconds * 1000000;

    /* Slow triangular PV production curve between 2.5 kW and 4.0 kW (120 s period) */
    uint32_t phase = (uint32_t)((now / 1000000) % 120);
    uint32_t offset = (phase < 60) ? (phase * 25) : ((60 - (phase - 60)) * 25);
    int32_t pv_w = 2500 + (int32_t)offset;
    int32_t pv1_w = (pv_w * 70) / 100;
    int32_t pv2_w = pv_w - pv1_w;

    /* Load follows a slower curve between 800 W and 2200 W (80 s period) */
    uint32_t lphase = (uint32_t)((now / 1000000) % 80);
    int32_t load_w = 800 + (int32_t)((lphase < 40) ? lphase * 35 : (40 - (lphase - 40)) * 35);

    /* Battery absorbs/supplies the difference; positive = charging */
    int32_t batt_w = pv_w - load_w;
    int32_t batt_ma = (batt_w * 1000) / 52; /* mA at ~52 V */

    s_pv_energy_wh += (uint32_t)(pv_w * seconds / 3600);
    s_total_energy_wh += (uint32_t)(pv_w * seconds / 3600);

    /* Total PV input power, 0.001 kW */
    reg_set_i32(39118, pv_w);
    /* Inverter R phase current, 0.001 A */
    reg_set_i32(39126, (pv_w * 1000) / 230);
    reg_set_i32(39128, 0);
    reg_set_i32(39130, 0);
    /* Active power, 0.001 kW */
    reg_set_i32(39134, pv_w);
    reg_set_i32(39136, 0); /* Reactive power */
    /* Meter collection: > 0 export, < 0 import */
    reg_set_i32(39168, pv_w - load_w - ((batt_w > 0) ? batt_w : 0));
    /* Battery power (storage module 1), W */
    reg_set_i32(39162, batt_w);
    reg_set_i32(39210, load_w); /* EPS R phase power */
    reg_set_i32(39212, 0);
    reg_set_i32(39214, 0);
    reg_set_i32(39216, load_w); /* EPS combined power */
    reg_set_i32(39219, load_w); /* Load R phase power */
    reg_set_i32(39221, 0);
    reg_set_i32(39223, 0);
    reg_set_i32(39225, load_w); /* Load combined power */
    reg_set_i(39227, 520);      /* Battery1 voltage */
    reg_set_i32(39228, batt_ma); /* Battery1 current, 0.001 A */
    reg_set_i32(39230, batt_w);  /* Battery1 power, W */
    reg_set_i32(39237, batt_w);  /* Battery combined power, W */
    reg_set_i32(39248, pv_w);    /* INV R phase active power, W */
    reg_set_i32(39250, 0);
    reg_set_i32(39252, 0);
    reg_set_i32(39279, pv1_w);   /* PV1 power, W */
    reg_set_i32(39281, pv2_w);   /* PV2 power, W */
    /* Inverter phase currents */
    reg_set_i32(39126, (pv_w * 1000) / 230);
    /* Energy counters: 0.01 kWh */
    reg_set_u32(39149, s_total_energy_wh / 10);
    reg_set_u32(39151, s_pv_energy_wh / 10);
    /* Battery SoC drift with the battery power (very slow) */
    int soc = (int)reg_get(31038);
    if (batt_w > 50) {
        soc += (batt_w > 1500) ? 1 : 0;
    } else if (batt_w < -50) {
        soc -= (batt_w < -1500) ? 1 : 0;
    }
    if (soc < 100) {
        soc = 100;
    }
    if (soc > 980) {
        soc = 980;
    }
    reg_set_i(31038, soc);
    reg_set_i(31024, soc);
    reg_set_i(31035, (int)((batt_w * 100) / 52)); /* 0.01 A */
}

void foxess_emulator_init(void)
{
    for (int i = 0; i < s_block_count; i++) {
        free(s_blocks[i].regs);
        s_blocks[i].regs = NULL;
    }
    s_block_count = 0;
    s_last_tick_us = 0;
    s_pv_energy_wh = 1234;    /* 12.34 kWh generated "today" */
    s_total_energy_wh = 1234567; /* 12345.67 kWh lifetime */

    populate_static();
    s_ready = true;
    ESP_LOGI(TAG, "FoxESS H3-10.0-E emulator ready (registers 30000+, 39000+, 31000+)");
}

/* ------------------------------------------------------------------------- */
/* Modbus PDU handling                                                       */
/* ------------------------------------------------------------------------- */

static size_t make_exception(uint8_t func, uint8_t code, uint8_t *resp)
{
    resp[0] = (uint8_t)(func | 0x80);
    resp[1] = code;
    return 2;
}

static size_t handle_read(uint8_t func, const uint8_t *req, size_t req_len, uint8_t *resp)
{
    if (req_len < 5) {
        return make_exception(func, 0x03, resp); /* illegal data value */
    }
    uint16_t addr = (uint16_t)((req[1] << 8) | req[2]);
    uint16_t qty = (uint16_t)((req[3] << 8) | req[4]);
    if (qty < 1 || qty > 125 || (uint32_t)addr + qty > 0x10000) {
        return make_exception(func, 0x02, resp); /* illegal data address */
    }
    resp[0] = func;
    resp[1] = (uint8_t)(qty * 2);
    for (uint16_t i = 0; i < qty; i++) {
        uint16_t v = reg_get((uint16_t)(addr + i));
        resp[2 + i * 2] = (uint8_t)(v >> 8);
        resp[3 + i * 2] = (uint8_t)(v & 0xFF);
    }
    return (size_t)2 + (size_t)qty * 2;
}

static size_t handle_write_single(uint8_t func, const uint8_t *req, size_t req_len, uint8_t *resp)
{
    if (req_len < 5) {
        return make_exception(func, 0x03, resp);
    }
    uint16_t addr = (uint16_t)((req[1] << 8) | req[2]);
    uint16_t value = (uint16_t)((req[3] << 8) | req[4]);
    reg_set(addr, value);
    memcpy(resp, req, 5);
    return 5;
}

static size_t handle_write_multiple(uint8_t func, const uint8_t *req, size_t req_len, uint8_t *resp)
{
    if (req_len < 6) {
        return make_exception(func, 0x03, resp);
    }
    uint16_t addr = (uint16_t)((req[1] << 8) | req[2]);
    uint16_t qty = (uint16_t)((req[3] << 8) | req[4]);
    uint8_t bc = req[5];
    if (qty < 1 || qty > 123 || bc != qty * 2 || req_len < (size_t)6 + bc) {
        return make_exception(func, 0x03, resp);
    }
    if ((uint32_t)addr + qty > 0x10000) {
        return make_exception(func, 0x02, resp);
    }
    for (uint16_t i = 0; i < qty; i++) {
        uint16_t v = (uint16_t)((req[6 + i * 2] << 8) | req[7 + i * 2]);
        reg_set((uint16_t)(addr + i), v);
    }
    resp[0] = func;
    resp[1] = req[1];
    resp[2] = req[2];
    resp[3] = req[3];
    resp[4] = req[4];
    return 5;
}

bool foxess_emulator_handle(uint8_t unit, const uint8_t *req, size_t req_len,
                            uint8_t *resp, size_t *resp_len)
{
    (void)unit;
    if (!s_ready) {
        foxess_emulator_init();
    }
    if (req == NULL || resp == NULL || resp_len == NULL || req_len < 1) {
        return false;
    }

    update_live();

    uint8_t func = req[0];
    size_t len;
    switch (func) {
    case 0x03: /* read holding registers */
    case 0x04: /* read input registers (H3 exposes the same map here) */
        len = handle_read(func, req, req_len, resp);
        break;
    case 0x06: /* write single register */
        len = handle_write_single(func, req, req_len, resp);
        break;
    case 0x10: /* write multiple registers */
        len = handle_write_multiple(func, req, req_len, resp);
        break;
    default:
        len = make_exception(func, 0x01, resp); /* illegal function */
        break;
    }
    *resp_len = len;
    return true;
}
