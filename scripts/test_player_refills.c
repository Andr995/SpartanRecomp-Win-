/* Exercise the runtime's inventory guards with synthetic guest RAM, no game required.
 * gcc -std=c11 scripts/test_player_refills.c -o build/test_player_refills.exe */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

static unsigned char ram[0x4000000];
static uint16_t LD16(uint32_t a) { uint16_t v; memcpy(&v, ram + a, 2); return v; }
static uint32_t LD32(uint32_t a) { uint32_t v; memcpy(&v, ram + a, 4); return v; }
static void ST16(uint32_t a, uint16_t v) { memcpy(ram + a, &v, 2); }
static void ST32(uint32_t a, uint32_t v) { memcpy(ram + a, &v, 4); }
#include "../runtime/player_refills.h"

int main(void) {
    const uint32_t actor = 0x500000, bag = 0x600000, stats = 0x312fc0, bar = 0x317f30;
    ST32(0x3357c4, actor);
    ST32(actor, 0x298008);
    ST32(actor + 0xd4, bag);
    ST32(actor + 0xd8, bar);
    ST32(actor + 0x3a0, stats);
    ST16(stats + 0x52, 133);
    ST16(bar + 0x18, 100);
    for (int mask = 0; mask < 8; mask++) {
        ST16(actor + 0x3aa, 32);
        ST16(bar + 0x1a, 0);
        ST32(bag + 0x2c, 5);
        stw_refill_player(mask & 1, mask & 2, mask & 4);
        assert(LD16(actor + 0x3aa) == (mask & 1 ? 133 : 32));
        assert(LD16(bar + 0x1a) == (mask & 2 ? 100 : 0));
        assert(LD32(bag + 0x2c) == (mask & 4 ? 30 : 5));
    }
    ST16(actor + 0x3aa, 0);
    ST16(bar + 0x1a, 1);
    stw_refill_player(1,1,1);
    assert(!LD16(actor + 0x3aa) && LD16(bar + 0x1a) == 1);
    ST16(actor + 0x3aa, 45);
    ST32(actor, 0);
    stw_refill_player(1,1,1);
    assert(LD16(actor + 0x3aa) == 45);
    ST32(actor, 0x298008);
    ST32(actor + 0xd4, 0xfffffff0);
    stw_refill_player(0,0,1);
    ST32(0x3357c4, 0);
    stw_refill_player(1,1,1);
    ST32(0x3357c4, 0x03fffffc);
    stw_refill_player(1,1,1);
    assert(LD16(actor + 0x3aa) == 45 && LD16(bar + 0x1a) == 1);
    puts("Player refill tests passed.");
}
