/* Shared UEFI/kernel durable state. Sector offsets are ESP-relative. */
#ifndef OPERTUR_UPDATE_STATE_H
#define OPERTUR_UPDATE_STATE_H
#define OP_UP_SECTOR 512U
#define OP_UP_ESP_SECTORS 81920U
#define OP_UP_META_0 12288U
#define OP_UP_META_1 12296U
#define OP_UP_SLOT_A 16384U
#define OP_UP_SLOT_B 49152U
#define OP_UP_SLOT_MAX ((16U << 20) - OP_UP_SECTOR)
#define OP_UP_STABLE 0U
#define OP_UP_ARMED 1U
#define OP_UP_ATTEMPTED 2U
#define OP_UP_MAGIC 0x3154414455504fULL
typedef struct {
    unsigned long long magic, generation;
    unsigned int active, phase, size[2], crc;
    unsigned int reserved;
    unsigned long long last_guest_release;
    unsigned char zero[464];
} op_update_state;
_Static_assert(sizeof(op_update_state) == OP_UP_SECTOR, "update sector layout");
_Static_assert(__builtin_offsetof(op_update_state, last_guest_release) == 40,
               "update release counter offset");

static inline unsigned int op_update_crc(const op_update_state* s) {
    const unsigned char* p = (const unsigned char*)s;
    unsigned int crc = ~0U;
    for (unsigned int i = 0; i < OP_UP_SECTOR; i++) {
        crc ^= (i >= 32 && i < 36) ? 0 : p[i];
        for (unsigned int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((0U - (crc & 1U)) & 0xedb88320U);
    }
    return ~crc;
}
static inline int op_update_valid(const op_update_state* s) {
    return s->magic == OP_UP_MAGIC && s->generation && s->generation < ~0ULL &&
           s->active < 2 && s->phase <= OP_UP_ATTEMPTED &&
           s->size[0] <= OP_UP_SLOT_MAX && s->size[1] <= OP_UP_SLOT_MAX &&
           s->size[s->active] && (!s->phase || s->size[1-s->active]) &&
           s->crc == op_update_crc(s);
}
static inline const op_update_state* op_update_latest(const op_update_state* a, const op_update_state* b) {
    int av = op_update_valid(a), bv = op_update_valid(b);
    if (!av) return bv ? b : 0;
    if (!bv) return a;
    if (a->generation == b->generation) return 0;
    return a->generation > b->generation ? a : b;
}
#endif
