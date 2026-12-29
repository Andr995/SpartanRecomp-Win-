/* PAL Xbox player layout for the XBE checked by stw_bytes_match_build.
 * Run on the game's own controller poll. Re-read the player slot each time:
 * loading a chapter replaces the actor and can temporarily clear the slot.
 * LD/ST are the runtime's guest RAM accessors. */
#ifndef STW_PLAYER_REFILLS_H
#define STW_PLAYER_REFILLS_H

static inline int stw_heap_object(uint32_t addr, uint32_t size) {
    return !(addr & 3) && addr >= 0x00400000u && addr <= 0x04000000u - size;
}

static inline void stw_refill_player(int health, int power, int arrows) {
    if (!(health || power || arrows)) return;
    uint32_t actor = LD32(0x3357c4);
    if (!stw_heap_object(actor, 0x3ac) || LD32(actor) != 0x298008 ||
        LD32(actor + 0xdc) != 0) return;
    /* Player attributes and power bar live in the title's static data.
     * Ignore NPCs, stale pointers and incompletely constructed actors. */
    uint32_t stats = LD32(actor + 0x3a0), bar = LD32(actor + 0xd8);
    if (stats != 0x312fc0 || bar != 0x317f30) return;

    /* Pickup routines 0x12b3c3, 0x100e20 and 0xa4910 use these same caps. */
    int hp = (int16_t)LD16(actor + 0x3aa), max_hp = (int16_t)LD16(stats + 0x52);
    if (hp <= 0 || hp > max_hp) return;
    if (health && hp < max_hp) ST16(actor + 0x3aa, max_hp);
    if (power) {
        uint16_t current = LD16(bar + 0x1a), limit = LD16(bar + 0x18);
        if (current < limit && limit <= 0x7fff) ST16(bar + 0x1a, limit);
    }
    if (arrows) {
        uint32_t inventory = LD32(actor + 0xd4);
        if (stw_heap_object(inventory, 0x30) && LD32(inventory + 0x2c) < 30)
            ST32(inventory + 0x2c, 30);
    }
}
#endif
