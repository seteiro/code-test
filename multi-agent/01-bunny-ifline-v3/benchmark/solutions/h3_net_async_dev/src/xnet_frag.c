#include "xnet_internal.h"

#include <stdlib.h>
#include <string.h>

static void slot_clear(xnet_frag_slot *slot)
{
    size_t index;
    for (index = 0; index < slot->piece_count; ++index) {
        xnet_block_release(slot->pieces[index]);
    }
    memset(slot, 0, sizeof(*slot));
}

static int interval_covered(const xnet_frag_slot *slot, uint32_t offset,
                            uint32_t length, unsigned char *preview)
{
    uint32_t position;
    memcpy(preview, slot->covered, sizeof(slot->covered));
    for (position = offset; position < offset + length; ++position) {
        unsigned chunk = position / 8u;
        unsigned bit = position % 8u;
        if ((preview[chunk] & (unsigned char)(1u << bit)) != 0) {
            return 1;
        }
        preview[chunk] |= (unsigned char)(1u << bit);
    }
    return 0;
}

static int preview_complete(const unsigned char *covered, uint32_t total)
{
    uint32_t position;
    for (position = 0; position < total; ++position) {
        unsigned chunk = position / 8u;
        unsigned bit = position % 8u;
        if ((covered[chunk] & (unsigned char)(1u << bit)) == 0) {
            return 0;
        }
    }
    return 1;
}

xnet_frag_engine *xnet_frag_create(xnet_pool *pool, size_t slot_count)
{
    xnet_frag_engine *engine;
    if (pool == NULL || slot_count == 0 || slot_count > 4096u) {
        return NULL;
    }
    engine = calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    engine->slots = calloc(slot_count, sizeof(*engine->slots));
    if (engine->slots == NULL) {
        free(engine);
        return NULL;
    }
    engine->pool = pool;
    engine->slot_count = slot_count;
    return engine;
}

void xnet_frag_destroy(xnet_frag_engine *engine)
{
    size_t index;
    if (engine == NULL) {
        return;
    }
    for (index = 0; index < engine->slot_count; ++index) {
        if (engine->slots[index].occupied) {
            slot_clear(&engine->slots[index]);
        }
    }
    free(engine->slots);
    free(engine);
}

xnet_frag_result xnet_frag_input(xnet_frag_engine *engine, uint32_t fragment_id,
                                 uint32_t offset, uint32_t total_length,
                                 int final_fragment, const void *payload,
                                 size_t payload_length, uint64_t now_ms,
                                 xnet_block **completed)
{
    xnet_frag_slot *slot = NULL;
    xnet_frag_slot fresh;
    xnet_block *incoming = NULL;
    xnet_block *output = NULL;
    unsigned char preview[256];
    size_t index;
    size_t free_index = engine->slot_count;
    int found = 0;
    int completes = 0;

    if (completed != NULL) {
        *completed = NULL;
    }
    if (engine == NULL || completed == NULL || payload_length == 0 ||
        payload == NULL || total_length == 0 ||
        total_length > XNET_MAX_REASSEMBLED ||
        payload_length > XNET_MAX_FRAGMENT ||
        offset > total_length ||
        payload_length > (size_t)(total_length - offset)) {
        return XNET_FRAG_DENIED;
    }
    if (final_fragment && (uint32_t)payload_length != total_length - offset) {
        return XNET_FRAG_DENIED;
    }
    incoming = xnet_pool_acquire(engine->pool);
    if (incoming == NULL) {
        return XNET_FRAG_DENIED;
    }
    memcpy(incoming->data, payload, payload_length);
    incoming->length = payload_length;

    for (index = 0; index < engine->slot_count; ++index) {
        if (!engine->slots[index].occupied && free_index == engine->slot_count) {
            free_index = index;
        }
        if (engine->slots[index].occupied &&
            engine->slots[index].fragment_id == fragment_id) {
            slot = &engine->slots[index];
            found = 1;
            break;
        }
    }
    if (found) {
        if (slot->total_length != total_length) {
            goto denied;
        }
    } else {
        if (engine->active_slots >= engine->slot_count) {
            goto denied;
        }
        memset(&fresh, 0, sizeof(fresh));
        fresh.fragment_id = fragment_id;
        fresh.total_length = total_length;
        fresh.first_seen_ms = now_ms;
        slot = &fresh;
    }
    if (slot->piece_count >= 8u ||
        interval_covered(slot, offset, (uint32_t)payload_length, preview)) {
        goto denied;
    }
    completes = (final_fragment || slot->final_seen) &&
                preview_complete(preview, total_length);
    if (completes) {
        output = xnet_pool_acquire(engine->pool);
        if (output == NULL) {
            goto denied;
        }
    }
    if (!found) {
        engine->slots[free_index] = fresh;
        slot = &engine->slots[free_index];
        slot->occupied = 1;
        ++engine->active_slots;
    }
    memcpy(slot->covered, preview, sizeof(preview));
    slot->pieces[slot->piece_count] = incoming;
    slot->offsets[slot->piece_count] = offset;
    slot->lengths[slot->piece_count] = (uint32_t)payload_length;
    ++slot->piece_count;
    slot->final_seen = slot->final_seen || final_fragment;
    if (completes) {
        for (index = 0; index < slot->piece_count; ++index) {
            memcpy(output->data + slot->offsets[index],
                   slot->pieces[index]->data, slot->lengths[index]);
        }
        output->length = total_length;
        slot_clear(slot);
        --engine->active_slots;
        ++engine->completions;
        *completed = output;
        return XNET_FRAG_COMPLETE;
    }
    return XNET_FRAG_ACCEPTED;

denied:
    xnet_block_release(incoming);
    ++engine->rejected;
    return XNET_FRAG_DENIED;
}

void xnet_frag_tick(xnet_frag_engine *engine, uint64_t now_ms)
{
    size_t index;
    if (engine == NULL) {
        return;
    }
    for (index = 0; index < engine->slot_count; ++index) {
        xnet_frag_slot *slot = &engine->slots[index];
        if (slot->occupied && now_ms - slot->first_seen_ms >= XNET_FRAG_TIMEOUT_MS) {
            slot_clear(slot);
            --engine->active_slots;
            ++engine->expirations;
        }
    }
}

size_t xnet_frag_active(const xnet_frag_engine *engine)
{
    return engine == NULL ? 0 : engine->active_slots;
}
