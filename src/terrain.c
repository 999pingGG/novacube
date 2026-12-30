#include <assert.h>
#include <float.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <novacube/macros.h>
NC_IGNORE_ALL_WARNINGS_BEGIN
#include <FastNoiseLite.h>
NC_IGNORE_ALL_WARNINGS_END
#include <SDL3/SDL.h>
#include <rapidhash.h>

#include <novacube/camera.h>
#include <novacube/cvar.h>
#include <novacube/cvkm.h>
#include <novacube/mesher.h>
#include <novacube/standard_functions.h>
#include <novacube/terrain.h>
#include <novacube/terrain_generation.h>

enum {
    NC__TERRAIN_LIGHT_MASK = 0x0f,
    NC__TERRAIN_LIGHT_CHANNEL_SHIFT = 4,
    NC__TERRAIN_MAX_LIGHT_LEVEL = 15,
    NC__TERRAIN_LIGHT_NODES_PER_CLOCK_READ = 64,
};

typedef struct nc__terrain_frustum_plane_t {
    float x;
    float y;
    float z;
    float distance;
    float aabb_radius;
} nc__terrain_frustum_plane_t;

typedef struct nc__terrain_light_node_t {
    // Keep coordinates rather than a chunk pointer because nodes can remain queued after the chunk is unloaded.
    vkm_ivec3 chunk_coords;
    uint16_t index;
    // The level to spread or, in the removal queues, the level the block had before going dark.
    uint8_t light_level;
} nc__terrain_light_node_t;

typedef struct nc__terrain_block_location_t {
    nc_chunk_t* chunk;
    uint16_t index;
} nc__terrain_block_location_t;

// Describes a step to one of the six neighbors in terms of block indices, so the floods never have to unpack them.
typedef struct nc__terrain_light_direction_t {
    vkm_bvec3 offset;
    int16_t index_delta;
    uint16_t axis_mask; // The index bits that hold the coordinate along this axis.
    uint16_t face;      // Value of those bits on the face where this step leaves the chunk.
} nc__terrain_light_direction_t;

#define NC__TERRAIN_CHUNK_COORDS_ARE_EQUAL(a, b) ((a).x == (b).x && (a).y == (b).y && (a).z == (b).z)

static uint64_t nc__terrain_hash_chunk_coords(const vkm_ivec3* coords) {
    return rapidhashNano(coords, sizeof(*coords));
}

static uint64_t nc__terrain_hash_chunk_xz_coords(const vkm_ivec2* coords) {
    return rapidhashNano(coords, sizeof(*coords));
}

#define TDS_TYPE nc__terrain_chunk_map
#define TDS_KEY_T vkm_ivec3
#define TDS_VALUE_T nc_chunk_t*
#define TDS_HASH_KEY(key) nc__terrain_hash_chunk_coords(&(key))
#define TDS_KEY_EQUALS(a, b) NC__TERRAIN_CHUNK_COORDS_ARE_EQUAL(a, b)
#include <tds/hashmap.h>

#define TDS_TYPE nc__terrain_chunk_column_map
#define TDS_KEY_T vkm_ivec2
#define TDS_VALUE_T nc_chunk_column_t*
#define TDS_HASH_KEY(key) nc__terrain_hash_chunk_xz_coords(&(key))
#define TDS_KEY_EQUALS(a, b) ((a).x == (b).x && (a).y == (b).y)
#include <tds/hashmap.h>

#define TDS_TYPE nc__terrain_light_queue
#define TDS_VALUE_T nc__terrain_light_node_t
#include <tds/queue.h>

#define TDS_TYPE nc__terrain_stream_queue
#define TDS_VALUE_T vkm_ivec3
#include <tds/queue.h>

typedef struct nc_terrain_t {
    nc__terrain_chunk_map chunks;
    nc__terrain_chunk_column_map chunk_columns;
    nc_renderer_texture_t* texture_array;
    nc_block_registry_t* block_registry;
    // The built-in generator is part of this terrain's identity and lifetime. A polymorphic generator can replace
    // this value later without imposing a second allocation today.
    nc_terrain_generator_t generator;
    // Coordinate-only queues deliberately tolerate stale entries: consumers recheck current residency and range.
    // clear() cancels pending work in O(1) while retaining queue storage; it never changes loaded chunks by itself.
    nc__terrain_stream_queue load_queue;
    nc__terrain_stream_queue unload_queue;
    // Chunks set MESH_PENDING before adding their coordinate, preventing duplicate rebuild work while loaded.
    nc__terrain_stream_queue mesh_queue;
    // The load and retention ellipsoids surround this chunk. The player may be up to NC__TERRAIN_STREAMING_LAG chunks
    // away from it horizontally.
    vkm_ivec3 streaming_center;
    uint16_t last_streaming_radius_xz;
    uint16_t last_streaming_radius_y;
    uint16_t last_streaming_hysteresis;
    bool streaming_center_is_valid;
    nc__terrain_light_queue light_queues[NC_TERRAIN_LIGHT_CHANNEL_COUNT];
    nc__terrain_light_queue light_removal_queues[NC_TERRAIN_LIGHT_CHANNEL_COUNT];
    uint64_t prepare_budget_ns;
    nc_terrain_timing_stats_t timing_stats;
} nc_terrain_t;

// Each local coordinate is a plain bit field of the block index, but only if the chunk size is a power of two.
static_assert((NC_CHUNK_SIZE & (NC_CHUNK_SIZE - 1)) == 0, "NC_CHUNK_SIZE must be a power of two");
#define NC__TERRAIN_X_MASK NC_CHUNK_COORDS_TO_INDEX(NC_CHUNK_SIZE - 1, 0, 0)
#define NC__TERRAIN_Y_MASK NC_CHUNK_COORDS_TO_INDEX(0, NC_CHUNK_SIZE - 1, 0)
#define NC__TERRAIN_Z_MASK NC_CHUNK_COORDS_TO_INDEX(0, 0, NC_CHUNK_SIZE - 1)
static const nc__terrain_light_direction_t nc__terrain_light_directions[] = {
    { { { -1,  0,  0 } }, NC_CHUNK_COORDS_TO_INDEX(-1,  0,  0), NC__TERRAIN_X_MASK, 0 },
    { { {  1,  0,  0 } }, NC_CHUNK_COORDS_TO_INDEX( 1,  0,  0), NC__TERRAIN_X_MASK, NC__TERRAIN_X_MASK },
    { { {  0, -1,  0 } }, NC_CHUNK_COORDS_TO_INDEX( 0, -1,  0), NC__TERRAIN_Y_MASK, 0 },
    { { {  0,  1,  0 } }, NC_CHUNK_COORDS_TO_INDEX( 0,  1,  0), NC__TERRAIN_Y_MASK, NC__TERRAIN_Y_MASK },
    { { {  0,  0, -1 } }, NC_CHUNK_COORDS_TO_INDEX( 0,  0, -1), NC__TERRAIN_Z_MASK, 0 },
    { { {  0,  0,  1 } }, NC_CHUNK_COORDS_TO_INDEX( 0,  0,  1), NC__TERRAIN_Z_MASK, NC__TERRAIN_Z_MASK },
};

// Returns NULL if the chunk isn't loaded.
static nc_chunk_t* nc__terrain_get_chunk(const nc_terrain_t* terrain, const vkm_ivec3* coords) {
    nc_chunk_t** chunk = nc__terrain_chunk_map_get(&terrain->chunks, *coords);
    return chunk ? *chunk : NULL;
}

// Returns NULL if no chunk in the column is loaded.
static nc_chunk_column_t* nc__terrain_get_chunk_column(const nc_terrain_t* terrain, const vkm_ivec2 coords) {
    nc_chunk_column_t** column = nc__terrain_chunk_column_map_get(&terrain->chunk_columns, coords);
    return column ? *column : NULL;
}

static nc_chunk_t* nc__terrain_lookup_chunk(void* context, const vkm_ivec3* coords) {
    return nc__terrain_get_chunk(context, coords);
}

static void nc__terrain_update_dirty_chunk_column(
    const nc_terrain_t* terrain,
    const vkm_ivec2 column_coords,
    nc_chunk_column_t* column
) {
    nc_chunk_column_update_dirty(
            column,
            &column_coords,
            terrain->block_registry,
            nc__terrain_lookup_chunk,
            (void*)terrain);
}

static const char* nc__terrain_textures[] = {
    "stone",
    "dirt",
    "grass",
    "torch",
    "torch_top",
    "testbox",
    "water",
    "sand",
};

static bool nc__terrain_blocks_light(const nc_terrain_t* terrain, const nc__terrain_block_location_t* location) {
    const nc_block_t* blocks = nc_block_registry_get_blocks(terrain->block_registry);
    return (blocks[location->chunk->blocks[location->index]].flags & NC_BLOCK_FLAG_BLOCKS_LIGHT) != 0;
}

static void nc__terrain_mark_chunk_dirty(nc_terrain_t* terrain, nc_chunk_t* chunk) {
    if (chunk->flags & NC_CHUNK_MESH_PENDING_BIT) {
        return;
    }
    chunk->flags &= ~NC_CHUNK_MESH_DEFERRED_BIT;
    chunk->flags |= NC_CHUNK_MESH_PENDING_BIT;
    nc__terrain_stream_queue_push(&terrain->mesh_queue, chunk->coords);
}

// Unloaded neighbors are left as NULL.
static void nc__terrain_get_neighborhood_blocks(const nc_chunk_t* chunk, const uint16_t* blocks[3][3][3]) {
    for (int x = 0; x < 3; x++) {
        for (int y = 0; y < 3; y++) {
            for (int z = 0; z < 3; z++) {
                const nc_chunk_t* neighbor = chunk->neighbors[x][y][z];
                blocks[x][y][z] = neighbor ? neighbor->blocks : NULL;
            }
        }
    }
}

// Points the chunk and its loaded neighbors at each other, or makes the neighbors forget about it.
//
// A new chunk can change face visibility, corner lighting, and ambient occlusion samples in all of its neighbors, so
// every one with a visible face close enough to notice must be rebuilt. That leaves out most of them: air, and whatever
// is buried underground.
//
// Losing a chunk rebuilds nothing. Faces against the void never exist, so all that a rebuild could do is remove faces
// that look away from the player. Not worth it: the neighbors keep showing what they showed while the chunk was there,
// and they get rebuilt if it ever comes back.
static void nc__terrain_link_chunk(nc_terrain_t* terrain, nc_chunk_t* chunk, const bool loaded) {
    for (int z = -1; z <= 1; z++) {
        for (int y = -1; y <= 1; y++) {
            for (int x = -1; x <= 1; x++) {
                vkm_ivec3 coords;
                nc_chunk_t* neighbor = nc_chunk_offset_coords(&chunk->coords, x, y, z, &coords)
                        ? nc__terrain_get_chunk(terrain, &coords)
                        : NULL;
                chunk->neighbors[x + 1][y + 1][z + 1] = neighbor;
                if (neighbor) {
                    neighbor->neighbors[1 - x][1 - y][1 - z] = loaded ? chunk : NULL;
                    if (!loaded) {
                        continue;
                    }
                    // A deferred neighbor may have been waiting for precisely this chunk, so always give it a chance.
                    bool dirty = neighbor == chunk || (neighbor->flags & NC_CHUNK_MESH_DEFERRED_BIT);
                    if (!dirty && !(neighbor->flags & NC_CHUNK_MESH_PENDING_BIT)) {
                        const uint16_t* blocks[3][3][3];
                        nc__terrain_get_neighborhood_blocks(neighbor, blocks);
                        dirty = nc_mesher_chunk_depends_on_neighbor(
                                terrain->block_registry,
                                blocks,
                                (vkm_bvec3){ { (int8_t)-x, (int8_t)-y, (int8_t)-z } });
                    }
                    if (dirty) {
                        nc__terrain_mark_chunk_dirty(terrain, neighbor);
                    }
                }
            }
        }
    }
}

// A block edit can only affect chunks whose one-block meshing border contains the edited block.
static void nc__terrain_mark_block_chunks_dirty(nc_terrain_t* terrain, const nc__terrain_block_location_t* location) {
    vkm_ivec3 local_coords;
    NC_CHUNK_INDEX_TO_LOCAL_COORDS(location->index, local_coords);
    const int min_x = local_coords.x == 0 ? 0 : 1;
    const int max_x = local_coords.x == NC_CHUNK_SIZE - 1 ? 2 : 1;
    const int min_y = local_coords.y == 0 ? 0 : 1;
    const int max_y = local_coords.y == NC_CHUNK_SIZE - 1 ? 2 : 1;
    const int min_z = local_coords.z == 0 ? 0 : 1;
    const int max_z = local_coords.z == NC_CHUNK_SIZE - 1 ? 2 : 1;

    for (int z = min_z; z <= max_z; z++) {
        for (int y = min_y; y <= max_y; y++) {
            for (int x = min_x; x <= max_x; x++) {
                nc_chunk_t* affected = location->chunk->neighbors[x][y][z];
                if (affected) {
                    nc__terrain_mark_chunk_dirty(terrain, affected);
                }
            }
        }
    }
}

uint8_t nc_terrain_light_get(const uint8_t packed_light, const nc_terrain_light_channel_t channel) {
    return packed_light >> channel * NC__TERRAIN_LIGHT_CHANNEL_SHIFT & NC__TERRAIN_LIGHT_MASK;
}

void nc_terrain_light_set(
    uint8_t* packed_light,
    const nc_terrain_light_channel_t channel,
    const uint8_t light
) {
    NC_ASSERT(light <= 15);
    const int shift = channel * NC__TERRAIN_LIGHT_CHANNEL_SHIFT;
    const uint8_t mask = (uint8_t)(NC__TERRAIN_LIGHT_MASK << shift);
    *packed_light = (uint8_t)((*packed_light & ~mask) | light << shift);
}

uint8_t nc_terrain_light_get_block(const uint8_t packed_light) {
    return nc_terrain_light_get(packed_light, NC_TERRAIN_LIGHT_CHANNEL_BLOCK);
}

uint8_t nc_terrain_light_get_sky(const uint8_t packed_light) {
    return nc_terrain_light_get(packed_light, NC_TERRAIN_LIGHT_CHANNEL_SKY);
}

void nc_terrain_light_set_block(uint8_t* packed_light, const uint8_t light) {
    nc_terrain_light_set(packed_light, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, light);
}

void nc_terrain_light_set_sky(uint8_t* packed_light, const uint8_t light) {
    nc_terrain_light_set(packed_light, NC_TERRAIN_LIGHT_CHANNEL_SKY, light);
}

// Queues the block to spread its current light. Level 1 has nothing left to give.
static void nc__terrain_queue_light_node(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const nc__terrain_block_location_t* location
) {
    const uint8_t light_level = nc_terrain_light_get(location->chunk->light_levels[location->index], channel);
    if (light_level > 1) {
        nc__terrain_light_queue_push(&terrain->light_queues[channel], (nc__terrain_light_node_t){
            .chunk_coords = location->chunk->coords,
            .index = location->index,
            .light_level = light_level,
        });
    }
}

// Changes the block's light and queues the removal of everything that could have depended on its old level.
static void nc__terrain_remove_block_light(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const nc__terrain_block_location_t* location,
    const uint8_t new_light_level
) {
    uint8_t* packed_light = &location->chunk->light_levels[location->index];
    const uint8_t old_light_level = nc_terrain_light_get(*packed_light, channel);
    nc_terrain_light_set(packed_light, channel, new_light_level);
    if (old_light_level) {
        nc__terrain_light_queue_push(&terrain->light_removal_queues[channel], (nc__terrain_light_node_t){
            .chunk_coords = location->chunk->coords,
            .index = location->index,
            .light_level = old_light_level,
        });
    }
}

// Returns false if the neighbor isn't loaded.
static bool nc__terrain_get_light_neighbor(
    const nc__terrain_block_location_t* location,
    const nc__terrain_light_direction_t* direction,
    nc__terrain_block_location_t* result
) {
    if ((location->index & direction->axis_mask) != direction->face) {
        result->chunk = location->chunk;
        result->index = (uint16_t)(location->index + direction->index_delta);
        return true;
    }
    // A step crosses at most one face. The opposite face is at the other end of the axis, so 0 and 15 swap.
    const vkm_bvec3 offset = direction->offset;
    result->chunk = location->chunk->neighbors[offset.x + 1][offset.y + 1][offset.z + 1];
    result->index = location->index ^ direction->axis_mask;
    return result->chunk != NULL;
}

static void nc__terrain_queue_light_neighbors(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const nc__terrain_block_location_t* location
) {
    for (int i = 0; i < (int)NC_COUNTOF(nc__terrain_light_directions); i++) {
        nc__terrain_block_location_t neighbor;
        if (nc__terrain_get_light_neighbor(location, &nc__terrain_light_directions[i], &neighbor)) {
            nc__terrain_queue_light_node(terrain, channel, &neighbor);
        }
    }
}

static void nc__terrain_queue_chunk_boundary_light_removal(nc_terrain_t* terrain, nc_chunk_t* chunk) {
    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        for (int y = 0; y < NC_CHUNK_SIZE; y++) {
            for (int x = 0; x < NC_CHUNK_SIZE; x++) {
                if (x != 0 && x != NC_CHUNK_SIZE - 1
                        && y != 0 && y != NC_CHUNK_SIZE - 1
                        && z != 0 && z != NC_CHUNK_SIZE - 1) {
                    continue;
                }

                const nc__terrain_block_location_t location = {
                    .chunk = chunk,
                    .index = (uint16_t)NC_CHUNK_COORDS_TO_INDEX(x, y, z),
                };
                nc__terrain_remove_block_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &location, 0);
                nc__terrain_remove_block_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location, 0);
            }
        }
    }
}

static void nc__terrain_seed_chunk_block_light(nc_terrain_t* terrain, nc_chunk_t* chunk) {
    const nc_block_t* blocks = nc_block_registry_get_blocks(terrain->block_registry);
    // Most chunks are nothing but air, water, or stone. None of those emit light.
    if (!blocks[chunk->blocks[0]].light_emission && nc_chunk_is_uniform(chunk)) {
        return;
    }
    for (int index = 0; index < NC_BLOCKS_PER_CHUNK; index++) {
        const uint8_t light_emission = blocks[chunk->blocks[index]].light_emission;
        if (light_emission) {
            nc_terrain_light_set_block(&chunk->light_levels[index], light_emission);
            const nc__terrain_block_location_t location = { .chunk = chunk, .index = (uint16_t)index };
            nc__terrain_queue_light_node(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &location);
        }
    }
}

// Queues the source if its light can brighten the target.
static void nc__terrain_queue_light_edge(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const nc__terrain_block_location_t* source,
    const nc__terrain_block_location_t* target
) {
    const uint8_t from = nc_terrain_light_get(source->chunk->light_levels[source->index], channel);
    const uint8_t to = nc_terrain_light_get(target->chunk->light_levels[target->index], channel);
    if (from > to + 1 && !nc__terrain_blocks_light(terrain, target)) {
        nc__terrain_queue_light_node(terrain, channel, source);
    }
}

static void nc__terrain_queue_chunk_light_frontier(
    nc_terrain_t* terrain,
    nc_chunk_t* chunk,
    const nc_chunk_column_t* column
) {
    const int64_t chunk_min_y = (int64_t)chunk->coords.y * NC_CHUNK_SIZE;
    const int64_t chunk_max_y = chunk_min_y + NC_CHUNK_SIZE - 1;

    // Within a chunk, direct sky can enter indirect space only across a horizontal heightmap discontinuity. Check only
    // the vertical interval between the two top blockers instead of inspecting all six neighbors of every voxel.
    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            const int32_t top = column->top_light_blocking_blocks[NC_CHUNK_COLUMN_COORDS_TO_INDEX(x, z)];
            for (int direction = 0; direction < 2; direction++) {
                const int neighbor_x = x + (direction == 0);
                const int neighbor_z = z + (direction == 1);
                if (neighbor_x >= NC_CHUNK_SIZE || neighbor_z >= NC_CHUNK_SIZE) {
                    continue;
                }

                const int neighbor_column_index = NC_CHUNK_COLUMN_COORDS_TO_INDEX(neighbor_x, neighbor_z);
                const int32_t neighbor_top = column->top_light_blocking_blocks[neighbor_column_index];
                const int64_t first_world_y = vkm_max(chunk_min_y, (int64_t)vkm_min(top, neighbor_top) + 1);
                const int64_t last_world_y = vkm_min(chunk_max_y, vkm_max(top, neighbor_top));
                for (int64_t world_y = first_world_y; world_y <= last_world_y; world_y++) {
                    const int y = (int)(world_y - chunk_min_y);
                    const nc__terrain_block_location_t location = {
                        .chunk = chunk,
                        .index = (uint16_t)NC_CHUNK_COORDS_TO_INDEX(x, y, z),
                    };
                    const nc__terrain_block_location_t neighbor = {
                        .chunk = chunk,
                        .index = (uint16_t)NC_CHUNK_COORDS_TO_INDEX(neighbor_x, y, neighbor_z),
                    };
                    // The column with the lower top is the one that sees the sky here.
                    const bool from_here = top < neighbor_top;
                    nc__terrain_queue_light_edge(
                            terrain,
                            NC_TERRAIN_LIGHT_CHANNEL_SKY,
                            from_here ? &location : &neighbor,
                            from_here ? &neighbor : &location);
                }
            }
        }
    }

    // Chunk loading creates new light paths only across the six touching faces. Compare each pair of faces directly;
    // both directions are checked so either chunk can refill the other.
    for (int i = 0; i < (int)NC_COUNTOF(nc__terrain_light_directions); i++) {
        const nc__terrain_light_direction_t* direction = &nc__terrain_light_directions[i];
        const vkm_bvec3 offset = direction->offset;
        nc_chunk_t* neighbor_chunk = chunk->neighbors[offset.x + 1][offset.y + 1][offset.z + 1];
        if (!neighbor_chunk) {
            continue;
        }

        // Visit every index whose bits along this axis are zero: filling them with ones makes the increment carry
        // straight into the remaining two axes.
        const int axis_mask = direction->axis_mask;
        for (int j = 0; j < NC_BLOCKS_PER_CHUNK; j = ((j | axis_mask) + 1) & ~axis_mask) {
            const nc__terrain_block_location_t location = {
                .chunk = chunk,
                .index = (uint16_t)(j | direction->face),
            };
            const nc__terrain_block_location_t neighbor = {
                .chunk = neighbor_chunk,
                .index = (uint16_t)(location.index ^ axis_mask),
            };
            if (chunk->light_levels[location.index] == neighbor_chunk->light_levels[neighbor.index]) {
                continue;
            }
            // Emitters in the new chunk are already queued. Existing block light can enter from the other side.
            nc__terrain_queue_light_edge(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &neighbor, &location);
            nc__terrain_queue_light_edge(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &neighbor, &location);
            nc__terrain_queue_light_edge(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location, &neighbor);
        }
    }
}

// The heightmap already guarantees that every block above its top blocker is transparent. Assign only that direct-sky
// interval without looking blocks up or queueing every voxel. The frontier scan queues only the sources that can
// actually improve a darker neighbor.
static void nc__terrain_seed_chunk_sky_light(nc_chunk_t* chunk, const nc_chunk_column_t* column) {
    const int64_t chunk_min_y = (int64_t)chunk->coords.y * NC_CHUNK_SIZE;
    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            const int32_t top = column->top_light_blocking_blocks[NC_CHUNK_COLUMN_COORDS_TO_INDEX(x, z)];
            for (int64_t y = vkm_max((int64_t)top + 1 - chunk_min_y, 0); y < NC_CHUNK_SIZE; y++) {
                nc_terrain_light_set_sky(
                        &chunk->light_levels[NC_CHUNK_COORDS_TO_INDEX(x, y, z)], NC__TERRAIN_MAX_LIGHT_LEVEL);
            }
        }
    }
}

// A height change exposes or covers exactly (lower top, upper top]. Clip it to this chunk before touching any light.
// Rewriting the whole interval right away is what maintains this invariant, which both floods rely on:
//
//     A block has full skylight if, and only if, it's above the top light-blocking block of its column.
//
// So skylight never has to flood downwards at full strength, a full skylight block is always a source of its own, and
// both channels can share the same plain "lose one level per step" rule.
static void nc__terrain_update_sky_column(
    nc_terrain_t* terrain,
    nc_chunk_t* chunk,
    const int x,
    const int z,
    const int32_t old_top,
    const int32_t new_top
) {
    const int64_t chunk_min_y = (int64_t)chunk->coords.y * NC_CHUNK_SIZE;
    const int64_t first_y = vkm_max((int64_t)vkm_min(old_top, new_top) + 1 - chunk_min_y, 0);
    const int64_t last_y = vkm_min((int64_t)vkm_max(old_top, new_top) - chunk_min_y, NC_CHUNK_SIZE - 1);
    for (int64_t y = first_y; y <= last_y; y++) {
        const nc__terrain_block_location_t location = {
            .chunk = chunk,
            .index = (uint16_t)NC_CHUNK_COORDS_TO_INDEX(x, y, z),
        };
        if (new_top < old_top) {
            nc_terrain_light_set_sky(&chunk->light_levels[location.index], NC__TERRAIN_MAX_LIGHT_LEVEL);
            nc__terrain_queue_light_node(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location);
        } else {
            nc__terrain_remove_block_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location, 0);
        }
        nc__terrain_mark_block_chunks_dirty(terrain, &location);
    }
}

static void nc__terrain_reconcile_chunk_column_sky_light(
    nc_terrain_t* terrain,
    const vkm_ivec3* loaded_coords,
    const nc_chunk_column_t* column,
    const int32_t old_tops[NC_BLOCK_COLUMNS_PER_CHUNK]
) {
    int32_t first = INT32_MAX;
    int32_t last = INT32_MIN;
    for (int i = 0; i < NC_BLOCK_COLUMNS_PER_CHUNK; i++) {
        const int32_t old_top = old_tops[i];
        const int32_t new_top = column->top_light_blocking_blocks[i];
        if (old_top != new_top) {
            first = vkm_min(first, vkm_min(old_top, new_top) + 1);
            last = vkm_max(last, vkm_max(old_top, new_top));
        }
    }
    const int32_t bottom = vkm_max(nc_block_coord_to_chunk_coord(first), column->min_loaded_chunk_y);
    const int32_t top = vkm_min(nc_block_coord_to_chunk_coord(last), column->max_loaded_chunk_y);
    for (int32_t chunk_y = bottom; chunk_y <= top; chunk_y++) {
        if (chunk_y == loaded_coords->y) {
            continue; // The incoming chunk gets seeded separately.
        }
        const vkm_ivec3 coords = { { loaded_coords->x, chunk_y, loaded_coords->z } };
        nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, &coords);
        if (!chunk) {
            continue;
        }
        for (int z = 0; z < NC_CHUNK_SIZE; z++) {
            for (int x = 0; x < NC_CHUNK_SIZE; x++) {
                const int i = NC_CHUNK_COLUMN_COORDS_TO_INDEX(x, z);
                nc__terrain_update_sky_column(
                        terrain, chunk, x, z, old_tops[i], column->top_light_blocking_blocks[i]);
            }
        }
    }
}

// Pops nodes until one belongs to a loaded chunk. Returns false when there's no more work or the deadline passes.
// Consecutive nodes tend to share a chunk, so passing the previous location back in avoids most hashmap lookups.
static bool nc__terrain_pop_light_node(
    const nc_terrain_t* terrain,
    nc__terrain_light_queue* queue,
    const uint64_t deadline,
    unsigned* visited_count,
    nc__terrain_block_location_t* location,
    uint8_t* light_level
) {
    while (nc__terrain_light_queue_count(queue)) {
        // Reading the clock can take longer than visiting a node, so only do it once in a while.
        if ((*visited_count)++ % NC__TERRAIN_LIGHT_NODES_PER_CLOCK_READ == 0 && SDL_GetTicksNS() >= deadline) {
            return false;
        }

        const nc__terrain_light_node_t node = nc__terrain_light_queue_pop(queue);
        if (!location->chunk || !NC__TERRAIN_CHUNK_COORDS_ARE_EQUAL(location->chunk->coords, node.chunk_coords)) {
            location->chunk = nc__terrain_get_chunk(terrain, &node.chunk_coords);
        }
        // The chunk may have been unloaded since the node was queued. Dangling pointer successfully avoided!
        if (location->chunk) {
            location->index = node.index;
            *light_level = node.light_level;
            return true;
        }
    }
    return false;
}

// Returns false if the deadline passed before finishing.
static bool nc__terrain_remove_light(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const uint64_t deadline
) {
    const nc_block_t* blocks = nc_block_registry_get_blocks(terrain->block_registry);
    nc__terrain_light_queue* queue = &terrain->light_removal_queues[channel];
    nc__terrain_block_location_t location = { 0 };
    uint8_t removed_light_level;
    unsigned visited_count = 0;
    while (nc__terrain_pop_light_node(terrain, queue, deadline, &visited_count, &location, &removed_light_level)) {
        for (int i = 0; i < (int)NC_COUNTOF(nc__terrain_light_directions); i++) {
            nc__terrain_block_location_t neighbor;
            if (!nc__terrain_get_light_neighbor(&location, &nc__terrain_light_directions[i], &neighbor)) {
                continue;
            }
            const uint8_t light_level = nc_terrain_light_get(
                    neighbor.chunk->light_levels[neighbor.index], channel);
            if (!light_level) {
                continue;
            }

            // Only a dimmer neighbor could have depended on this edge, and even then it keeps whatever it emits.
            // Direct sky needs no special treatment: full skylight is never dimmer than the light being removed.
            if (light_level < removed_light_level) {
                const uint8_t light_emission = channel == NC_TERRAIN_LIGHT_CHANNEL_BLOCK
                        ? blocks[neighbor.chunk->blocks[neighbor.index]].light_emission
                        : 0;
                if (light_emission != light_level) {
                    nc__terrain_remove_block_light(terrain, channel, &neighbor, light_emission);
                    nc__terrain_mark_block_chunks_dirty(terrain, &neighbor);
                }
            }
            // Whatever survived has to refill the region that just went dark.
            nc__terrain_queue_light_node(terrain, channel, &neighbor);
        }
    }
    return nc__terrain_light_queue_count(queue) == 0;
}

// Returns false if the deadline passed before finishing.
static bool nc__terrain_propagate_light(
    nc_terrain_t* terrain,
    const nc_terrain_light_channel_t channel,
    const uint64_t deadline
) {
    nc__terrain_light_queue* queue = &terrain->light_queues[channel];
    nc__terrain_block_location_t location = { 0 };
    uint8_t light_level;
    unsigned visited_count = 0;
    while (nc__terrain_pop_light_node(terrain, queue, deadline, &visited_count, &location, &light_level)) {
        // If the light changed after queueing this node, then either it went dark or a newer node took over. The
        // coordinates may also belong to a freshly reloaded chunk, but spreading light it really has is always valid.
        if (nc_terrain_light_get(location.chunk->light_levels[location.index], channel) != light_level) {
            continue;
        }

        const uint8_t propagated = (uint8_t)(light_level - 1);
        for (int i = 0; i < (int)NC_COUNTOF(nc__terrain_light_directions); i++) {
            nc__terrain_block_location_t neighbor;
            if (!nc__terrain_get_light_neighbor(&location, &nc__terrain_light_directions[i], &neighbor)) {
                continue;
            }
            uint8_t* packed_light = &neighbor.chunk->light_levels[neighbor.index];
            if (nc_terrain_light_get(*packed_light, channel) >= propagated
                    || nc__terrain_blocks_light(terrain, &neighbor)) {
                continue;
            }

            nc_terrain_light_set(packed_light, channel, propagated);
            nc__terrain_mark_block_chunks_dirty(terrain, &neighbor);
            nc__terrain_queue_light_node(terrain, channel, &neighbor);
        }
    }
    return nc__terrain_light_queue_count(queue) == 0;
}

static bool nc__terrain_normal_is_zero(const vkm_bvec3 normal) {
    return normal.x == 0 && normal.y == 0 && normal.z == 0;
}

bool nc_terrain_get_block(const nc_terrain_t* terrain, const vkm_ivec3* block_coords, uint16_t* block) {
    vkm_ivec3 chunk_coords;
    nc_block_to_chunk_coords(block_coords, &chunk_coords);
    const nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, &chunk_coords);
    if (!chunk) {
        return false;
    }

    vkm_ivec3 local_coords;
    nc_block_to_chunk_local_coords(block_coords, &chunk_coords, &local_coords);

    if (block) {
        *block = chunk->blocks[NC_CHUNK_COORDS_TO_INDEX(local_coords.x, local_coords.y, local_coords.z)];
    }
    return true;
}

static bool nc__terrain_set_world_block(nc_terrain_t* terrain, const vkm_ivec3* block_coords, const uint16_t block) {
    vkm_ivec3 chunk_coords;
    nc_block_to_chunk_coords(block_coords, &chunk_coords);
    nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, &chunk_coords);
    if (!chunk) {
        return false;
    }

    vkm_ivec3 local_coords;
    nc_block_to_chunk_local_coords(block_coords, &chunk_coords, &local_coords);

    const nc__terrain_block_location_t location = {
        .chunk = chunk,
        .index = (uint16_t)NC_CHUNK_COORDS_TO_INDEX(local_coords.x, local_coords.y, local_coords.z),
    };
    uint16_t* slot = &chunk->blocks[location.index];
    if (*slot == block) {
        return true;
    }

    const nc_block_t* old_block = nc_block_registry_get(terrain->block_registry, (nc_block_type_t)*slot);
    const nc_block_t* new_block = nc_block_registry_get(terrain->block_registry, (nc_block_type_t)block);
    const bool opacity_changed = ((old_block->flags ^ new_block->flags) & NC_BLOCK_FLAG_BLOCKS_LIGHT) != 0;
    *slot = block;
    nc__terrain_mark_block_chunks_dirty(terrain, &location);

    if (old_block->light_emission != new_block->light_emission || opacity_changed) {
        nc__terrain_remove_block_light(
                terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &location, new_block->light_emission);
        nc__terrain_queue_light_node(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &location);
        // Requeue nearby surviving light. This is necessary when an opaque block becomes transparent and also
        // refills any gaps left by the removal pass.
        nc__terrain_queue_light_neighbors(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, &location);
    }
    if (!opacity_changed) {
        return true;
    }

    const vkm_ivec2 column_coords = nc_chunk_to_chunk_column_coords(&chunk_coords);
    nc_chunk_column_t* column = nc__terrain_get_chunk_column(terrain, column_coords);
    const int column_index = NC_CHUNK_COLUMN_COORDS_TO_INDEX(local_coords.x, local_coords.z);
    const int32_t old_top = column->top_light_blocking_blocks[column_index];
    if (new_block->flags & NC_BLOCK_FLAG_BLOCKS_LIGHT) {
        nc__terrain_remove_block_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location, 0);
        column->top_light_blocking_blocks[column_index] = vkm_max(old_top, block_coords->y);
    } else {
        nc__terrain_queue_light_neighbors(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, &location);
        if (block_coords->y == old_top) {
            nc_chunk_column_dirty_bitset_set(&column->dirty_top_light_blocking_blocks, column_index);
            nc__terrain_update_dirty_chunk_column(terrain, column_coords, column);
        }
    }

    const int32_t new_top = column->top_light_blocking_blocks[column_index];
    if (new_top != old_top) {
        const int32_t first = nc_block_coord_to_chunk_coord(vkm_min(old_top, new_top) + 1);
        const int32_t last = nc_block_coord_to_chunk_coord(vkm_max(old_top, new_top));
        const int32_t bottom = vkm_max(first, column->min_loaded_chunk_y);
        const int32_t top = vkm_min(last, column->max_loaded_chunk_y);
        for (int32_t chunk_y = bottom; chunk_y <= top; chunk_y++) {
            const vkm_ivec3 coords = { { chunk_coords.x, chunk_y, chunk_coords.z } };
            nc_chunk_t* affected = nc__terrain_get_chunk(terrain, &coords);
            if (affected) {
                nc__terrain_update_sky_column(
                        terrain, affected, local_coords.x, local_coords.z, old_top, new_top);
            }
        }
    }

    return true;
}

// The blocks pointer is optional. If NULL, then the chunk will be filled with air.
static void nc__terrain_load_or_replace_chunk(
    nc_terrain_t* terrain,
    const vkm_ivec3* coords,
    const uint16_t blocks[NC_BLOCKS_PER_CHUNK]
) {
    NC_ASSERT(nc_chunk_coords_are_valid(coords));

    nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, coords);
    const bool replacing = chunk != NULL;
    if (replacing) {
        nc__terrain_queue_chunk_boundary_light_removal(terrain, chunk);
        memset(chunk->light_levels, 0, sizeof(chunk->light_levels));
        nc_chunk_replace_blocks(chunk, blocks);
    } else {
        chunk = nc_chunk_init(coords, blocks);
        const int chunk_was_added = nc__terrain_chunk_map_set(&terrain->chunks, *coords, chunk);
        NC_ASSERT(chunk_was_added);
        (void)chunk_was_added;
    }

    nc__terrain_link_chunk(terrain, chunk, true);

    const vkm_ivec2 column_coords = nc_chunk_to_chunk_column_coords(coords);
    nc_chunk_column_t* column = nc__terrain_get_chunk_column(terrain, column_coords);
    if (column) {
        int32_t old_top_light_blocking_blocks[NC_BLOCK_COLUMNS_PER_CHUNK];
        memcpy(old_top_light_blocking_blocks,
                column->top_light_blocking_blocks,
                sizeof(old_top_light_blocking_blocks));
        if (replacing) {
            // Rescan down from the old top, then include the incoming chunk in case it adds a higher blocker.
            nc_chunk_column_dirty_bitset_set_all(&column->dirty_top_light_blocking_blocks);
            nc__terrain_update_dirty_chunk_column(terrain, column_coords, column);
        } else {
            NC_ASSERT(column->ref_count < UINT32_MAX);
            column->ref_count++;
            column->min_loaded_chunk_y = vkm_min(column->min_loaded_chunk_y, coords->y);
            column->max_loaded_chunk_y = vkm_max(column->max_loaded_chunk_y, coords->y);
        }
        nc_chunk_column_include_chunk(column, chunk, terrain->block_registry);
        nc__terrain_reconcile_chunk_column_sky_light(terrain, coords, column, old_top_light_blocking_blocks);
    } else {
        NC_ASSERT(!replacing);
        column = nc_chunk_column_init(chunk);
        nc_chunk_column_include_chunk(column, chunk, terrain->block_registry);
        const int column_was_added = nc__terrain_chunk_column_map_set(
                &terrain->chunk_columns,
                column_coords,
                column);
        NC_ASSERT(column_was_added);
        (void)column_was_added;
    }
    nc__terrain_seed_chunk_block_light(terrain, chunk);
    nc__terrain_seed_chunk_sky_light(chunk, column);
    nc__terrain_queue_chunk_light_frontier(terrain, chunk, column);
}

static void nc__terrain_unload_chunk(nc_terrain_t* terrain, nc_renderer_t* renderer, const vkm_ivec3* coords) {
    NC_ASSERT(nc_chunk_coords_are_valid(coords));

    nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, coords);
    if (!chunk) {
        return;
    }

    const vkm_ivec2 column_coords = nc_chunk_to_chunk_column_coords(coords);
    nc_chunk_column_t* column = nc__terrain_get_chunk_column(terrain, column_coords);
    NC_ASSERT(column && column->ref_count > 0);
    if (nc_chunk_column_dirty_bitset_any(&column->dirty_top_light_blocking_blocks)) {
        nc__terrain_update_dirty_chunk_column(terrain, column_coords, column);
    }

    // WARNING: Unloaded chunks provide no new light, but unloading never retracts light already propagated into
    // remaining chunks. Future light-sensitive gameplay must not run in chunks touching an unloaded chunk; their
    // lighting is deliberately an unresolved streaming-boundary approximation.

    nc__terrain_chunk_map_remove(&terrain->chunks, *coords);
    nc__terrain_link_chunk(terrain, chunk, false);

    column->ref_count--;
    if (column->ref_count == 0) {
        nc_chunk_column_fini(column);
        const int column_was_removed = nc__terrain_chunk_column_map_remove(&terrain->chunk_columns, column_coords);
        NC_ASSERT(column_was_removed);
        (void)column_was_removed;
    } else if (coords->y == column->min_loaded_chunk_y || coords->y == column->max_loaded_chunk_y) {
        // Only an extreme can change. Find the new min/max chunk.
        if (coords->y == column->min_loaded_chunk_y) {
            int32_t new_min_loaded_chunk_y = INT32_MAX;
            for (int64_t y = (int64_t)coords->y + 1; y <= column->max_loaded_chunk_y; y++) {
                const vkm_ivec3 candidate_coords = { { coords->x, (int32_t)y, coords->z } };
                if (nc__terrain_get_chunk(terrain, &candidate_coords)) {
                    new_min_loaded_chunk_y = (int32_t)y;
                    break;
                }
            }
            NC_ASSERT(new_min_loaded_chunk_y != INT32_MAX);
            column->min_loaded_chunk_y = new_min_loaded_chunk_y;
        }
        if (coords->y == column->max_loaded_chunk_y) {
            int32_t new_max_loaded_chunk_y = INT32_MIN;
            for (int64_t y = (int64_t)coords->y - 1; y >= column->min_loaded_chunk_y; y--) {
                const vkm_ivec3 candidate_coords = { { coords->x, (int32_t)y, coords->z } };
                if (nc__terrain_get_chunk(terrain, &candidate_coords)) {
                    new_max_loaded_chunk_y = (int32_t)y;
                    break;
                }
            }
            NC_ASSERT(new_max_loaded_chunk_y != INT32_MIN);
            column->max_loaded_chunk_y = new_max_loaded_chunk_y;
        }
    }

    nc_chunk_fini(renderer, chunk);
}

uint32_t nc_terrain_get_loaded_chunk_count(const nc_terrain_t* terrain) {
    return nc__terrain_chunk_map_count(&terrain->chunks);
}

static bool nc__terrain_chunk_is_in_ellipsoid(
    const vkm_ivec3* coords,
    const vkm_ivec3* center,
    const uint32_t radius_xz,
    const uint32_t radius_y
) {
    const int64_t dx = (int64_t)coords->x - center->x;
    const int64_t dy = (int64_t)coords->y - center->y;
    const int64_t dz = (int64_t)coords->z - center->z;
    if ((radius_xz == 0 && (dx != 0 || dz != 0)) || (radius_y == 0 && dy != 0)) {
        return false;
    }

    double distance = 0.0;
    if (radius_xz) {
        distance += ((double)dx * (double)dx + (double)dz * (double)dz)
                / ((double)radius_xz * (double)radius_xz);
    }
    if (radius_y) {
        distance += (double)dy * (double)dy / ((double)radius_y * (double)radius_y);
    }
    return distance <= 1.0;
}

static uint32_t nc__terrain_abs_chunk_delta(const int32_t a, const int32_t b) {
    const int64_t delta = (int64_t)a - b;
    return (uint32_t)(delta < 0 ? -delta : delta);
}

// Chebyshev distance: max(|dx|, |dy|, |dz|).
static uint32_t nc__terrain_get_chunk_distance(const vkm_ivec3* a, const vkm_ivec3* b) {
    const uint32_t dx = nc__terrain_abs_chunk_delta(a->x, b->x);
    const uint32_t dy = nc__terrain_abs_chunk_delta(a->y, b->y);
    const uint32_t dz = nc__terrain_abs_chunk_delta(a->z, b->z);
    return dx > dy ? (dx > dz ? dx : dz) : (dy > dz ? dy : dz);
}

// How many chunks the player can stray from the streaming center, along X or Z, before the center catches up.
//
// Every time the center moves, the chunks at the edge of the loaded area get new neighbors, and many of them must be
// rebuilt. Moving it half as often, but twice as far, avoids about a third of those rebuilds. It also means that
// nothing is streamed at all while the player wanders back and forth across a chunk border. The price is that the
// terrain can end this many chunks closer to the player than the load radius says.
//
// The center never lags along Y. It wouldn't save any measurable work, and the vertical radius is so short that losing
// one more layer of chunks is easy to notice: the seabed is gone long before the surface of the sea.
#define NC__TERRAIN_STREAMING_LAG 1

// Tiny load radii can't afford any lag: the player's own chunk and everything around it must always be loaded.
static uint32_t nc__terrain_get_streaming_lag(const uint32_t radius_xz, const uint32_t radius_y) {
    const vkm_ivec3 farthest_touchable_chunk = { {
        NC__TERRAIN_STREAMING_LAG + 1,
        1,
        NC__TERRAIN_STREAMING_LAG + 1,
    } };
    return nc__terrain_chunk_is_in_ellipsoid(&farthest_touchable_chunk, &CVKM_IVEC3_ZERO, radius_xz, radius_y)
            ? NC__TERRAIN_STREAMING_LAG
            : 0;
}

// Appends every currently missing chunk in the load ellipsoid, nearest shells first. "Shell" is the integer
// Chebyshev distance max(|dx|, |dy|, |dz|) from center. Iterating shell before y/z/x makes the FIFO load the center,
// then its surrounding cube surface, and so on instead of drawing a snake from one corner of the bounding box.
//
// The four loops are therefore one priority loop plus three coordinate loops. The coordinate loops visit the
// ellipsoid's bounding box; the shell-distance and ellipsoid tests reject points that do not belong to this shell or
// to the ellipsoid. This repeats the bounding-box walk per shell, but queue construction is infrequent and the simple
// ordering avoids another sortable work array.
static void nc__terrain_enqueue_load_region(
    nc_terrain_t* terrain,
    const vkm_ivec3* center,
    const uint32_t radius_xz,
    const uint32_t radius_y
) {
    const uint32_t max_radius = radius_xz > radius_y ? radius_xz : radius_y;
    for (uint32_t shell = 0; shell <= max_radius; shell++) {
        for (int64_t y = (int64_t)center->y - radius_y; y <= (int64_t)center->y + radius_y; y++) {
            for (int64_t z = (int64_t)center->z - radius_xz; z <= (int64_t)center->z + radius_xz; z++) {
                for (int64_t x = (int64_t)center->x - radius_xz; x <= (int64_t)center->x + radius_xz; x++) {
                    if (x < NC_MIN_CHUNK_COORD || x > NC_MAX_CHUNK_COORD
                            || y < NC_MIN_CHUNK_COORD || y > NC_MAX_CHUNK_COORD
                            || z < NC_MIN_CHUNK_COORD || z > NC_MAX_CHUNK_COORD) {
                        continue;
                    }
                    const vkm_ivec3 coords = { { (int32_t)x, (int32_t)y, (int32_t)z } };
                    if (nc__terrain_get_chunk_distance(&coords, center) != shell
                            || !nc__terrain_chunk_is_in_ellipsoid(&coords, center, radius_xz, radius_y)
                            || nc__terrain_get_chunk(terrain, &coords)) {
                        continue;
                    }
                    nc__terrain_stream_queue_push(&terrain->load_queue, coords);
                }
            }
        }
    }
}

// Enqueues only the retention-ellipsoid slice abandoned by an ordinary move, one chunk past the streaming lag. Walking
// the old bounding box is bounded by the configured radii and avoids distance-testing the entire loaded hashmap. Queue
// entries store coordinates, so a later move or unload cannot leave dangling chunk pointers; pop-time validation
// rejects stale entries if the player moves back into their retention range.
static void nc__terrain_enqueue_incremental_unloads(
    nc_terrain_t* terrain,
    const vkm_ivec3* old_center,
    const vkm_ivec3* new_center,
    const uint32_t radius_xz,
    const uint32_t radius_y
) {
    for (int64_t y = (int64_t)old_center->y - radius_y; y <= (int64_t)old_center->y + radius_y; y++) {
        for (int64_t z = (int64_t)old_center->z - radius_xz; z <= (int64_t)old_center->z + radius_xz; z++) {
            for (int64_t x = (int64_t)old_center->x - radius_xz; x <= (int64_t)old_center->x + radius_xz; x++) {
                if (x < NC_MIN_CHUNK_COORD || x > NC_MAX_CHUNK_COORD
                        || y < NC_MIN_CHUNK_COORD || y > NC_MAX_CHUNK_COORD
                        || z < NC_MIN_CHUNK_COORD || z > NC_MAX_CHUNK_COORD) {
                    continue;
                }
                const vkm_ivec3 coords = { { (int32_t)x, (int32_t)y, (int32_t)z } };
                if (nc__terrain_chunk_is_in_ellipsoid(&coords, old_center, radius_xz, radius_y)
                        && !nc__terrain_chunk_is_in_ellipsoid(&coords, new_center, radius_xz, radius_y)) {
                    nc__terrain_stream_queue_push(&terrain->unload_queue, coords);
                }
            }
        }
    }
}

static void nc__terrain_rebuild_streaming_queues(
    nc_terrain_t* terrain,
    const vkm_ivec3* center,
    const uint32_t retain_radius_xz,
    const uint32_t retain_radius_y
) {
    // Clearing a TDS queue drops pending entries but retains its allocation. It does not load/unload any chunk.
    // Teleports invalidate both old priorities: rebuild unloads from actual residency and loads around the new center.
    nc__terrain_stream_queue_clear(&terrain->load_queue);
    nc__terrain_stream_queue_clear(&terrain->unload_queue);

    nc__terrain_chunk_map_iter_t it = nc__terrain_chunk_map_iter(&terrain->chunks);
    while (nc__terrain_chunk_map_next(&it)) {
        if (!nc__terrain_chunk_is_in_ellipsoid(&it.key, center, retain_radius_xz, retain_radius_y)) {
            nc__terrain_stream_queue_push(&terrain->unload_queue, it.key);
        }
    }
    nc__terrain_enqueue_load_region(
            terrain,
            center,
            terrain->last_streaming_radius_xz,
            terrain->last_streaming_radius_y);
}

// Whether some neighbor is missing, but within the load ellipsoid. The load queue holds every such chunk, so it will
// either arrive soon or fall out of range. Missing neighbors out of range don't count: the edge of the world has to be
// meshed too.
static bool nc__terrain_chunk_awaits_neighbors(const nc_terrain_t* terrain, const nc_chunk_t* chunk) {
    for (int x = -1; x <= 1; x++) {
        for (int y = -1; y <= 1; y++) {
            for (int z = -1; z <= 1; z++) {
                vkm_ivec3 coords;
                if (!chunk->neighbors[x + 1][y + 1][z + 1]
                        && nc_chunk_offset_coords(&chunk->coords, x, y, z, &coords)
                        && nc__terrain_chunk_is_in_ellipsoid(
                                &coords,
                                &terrain->streaming_center,
                                terrain->last_streaming_radius_xz,
                                terrain->last_streaming_radius_y)) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Moving the load ellipsoid can leave out the very neighbors that a deferred chunk was waiting for. Nothing would ever
// wake it up again, so queue all of them and let nc_terrain_prepare_render sort them out. Walking every loaded chunk is
// nothing special: nc_terrain_get_chunk_draws does it every frame.
static void nc__terrain_retry_deferred_meshes(nc_terrain_t* terrain) {
    nc__terrain_chunk_map_iter_t it = nc__terrain_chunk_map_iter(&terrain->chunks);
    while (nc__terrain_chunk_map_next(&it)) {
        if ((*it.value)->flags & NC_CHUNK_MESH_DEFERRED_BIT) {
            nc__terrain_mark_chunk_dirty(terrain, *it.value);
        }
    }
}

void nc_terrain_update(nc_terrain_t* terrain, nc_renderer_t* renderer, const vkm_vec3* player_position) {
    const uint64_t start = SDL_GetTicksNS();
    terrain->timing_stats = (nc_terrain_timing_stats_t){ 0 };
    terrain->prepare_budget_ns = 0;
    vkm_ivec3 center;
    if (!nc_world_position_to_chunk_coords(player_position, &center)) {
        return;
    }

    const uint16_t radius_xz = nc_cvar_get_terrain_load_radius_xz();
    const uint16_t radius_y = nc_cvar_get_terrain_load_radius_y();
    const uint16_t hysteresis = nc_cvar_get_terrain_hysteresis();
    const uint32_t retain_radius_xz = (uint32_t)radius_xz + hysteresis;
    const uint32_t retain_radius_y = (uint32_t)radius_y + hysteresis;
    const bool configuration_changed = radius_xz != terrain->last_streaming_radius_xz
            || radius_y != terrain->last_streaming_radius_y
            || hysteresis != terrain->last_streaming_hysteresis;
    const uint32_t streaming_lag = nc__terrain_get_streaming_lag(radius_xz, radius_y);
    const uint32_t distance_to_center = nc__terrain_get_chunk_distance(&center, &terrain->streaming_center);
    const bool center_changed = !terrain->streaming_center_is_valid
            || center.y != terrain->streaming_center.y
            || distance_to_center > streaming_lag;

    if (center_changed || configuration_changed) {
        // Walking only ever leaves the lag range by a single chunk. Whoever gets farther than that didn't walk.
        const bool teleport = !terrain->streaming_center_is_valid || configuration_changed
                || distance_to_center > streaming_lag + 1;
        const vkm_ivec3 old_center = terrain->streaming_center;
        terrain->streaming_center = center;
        terrain->last_streaming_radius_xz = radius_xz;
        terrain->last_streaming_radius_y = radius_y;
        terrain->last_streaming_hysteresis = hysteresis;
        terrain->streaming_center_is_valid = true;

        if (teleport) {
            nc__terrain_rebuild_streaming_queues(terrain, &center, retain_radius_xz, retain_radius_y);
        } else {
            nc__terrain_enqueue_incremental_unloads(
                    terrain, &old_center, &center, retain_radius_xz, retain_radius_y);
            // A FIFO assembled over several positions makes terrain crawl along the old path. Refresh only the
            // missing-load backlog so the current center is first. Queue clear cancels work only; resident chunks
            // remain in the hashmap, and enqueue_load_region filters them with coordinate lookups.
            nc__terrain_stream_queue_clear(&terrain->load_queue);
            nc__terrain_enqueue_load_region(terrain, &center, radius_xz, radius_y);
        }
        nc__terrain_retry_deferred_meshes(terrain);
    }

    // TODO: Make the streaming budget adaptable with FPS.
    // In the future, when we have a proper server-client, it will be adaptable to tickrate instead of FPS.
    const double budget_ms = nc_cvar_get_terrain_streaming_budget_ms();
    if (!(budget_ms > 0.0)) {
        return;
    }
    const uint64_t budget_ns = budget_ms >= (double)UINT64_MAX / 1000000.0
            ? UINT64_MAX
            : (uint64_t)(budget_ms * 1000000.0);
    // Residency owns the first half of the configured terrain budget; the other half is carried into lighting and
    // meshing by prepare_budget_ns. Within residency, reserve half (one quarter of the total) for unloads so an
    // expensive generation cannot starve memory reclamation. Unloads run first and donate unused time to loads.
    // Each chunk operation is atomic, so one operation may overrun its boundary; the next operation never starts
    // after the relevant deadline.
    const uint64_t residency_budget_ns = budget_ns / 2;
    const uint64_t residency_start = SDL_GetTicksNS();
    const uint64_t unload_budget_ns = residency_budget_ns / 2;
    while (nc__terrain_stream_queue_count(&terrain->unload_queue)
            && SDL_GetTicksNS() - residency_start < unload_budget_ns) {
        const vkm_ivec3 coords = nc__terrain_stream_queue_pop(&terrain->unload_queue);
        if (nc__terrain_get_chunk(terrain, &coords)
                && !nc__terrain_chunk_is_in_ellipsoid(
                        &coords, &terrain->streaming_center, retain_radius_xz, retain_radius_y)) {
            nc__terrain_unload_chunk(terrain, renderer, &coords);
        }
    }
    const uint64_t unloading_end = SDL_GetTicksNS();
    terrain->timing_stats.unloading_ms = (double)(unloading_end - residency_start) / 1000000.0;

    // Unused unload time is donated to loading, but loading can never consume the unload reservation.
    // This ensures the memory usage never keeps increasing until the time comes to unload chunks.
    while (nc__terrain_stream_queue_count(&terrain->load_queue)
            && SDL_GetTicksNS() - residency_start < residency_budget_ns) {
        const vkm_ivec3 coords = nc__terrain_stream_queue_pop(&terrain->load_queue);
        if (!nc__terrain_get_chunk(terrain, &coords)
                && nc__terrain_chunk_is_in_ellipsoid(
                        &coords, &terrain->streaming_center, radius_xz, radius_y)) {
            uint16_t blocks[NC_BLOCKS_PER_CHUNK];
            nc_terrain_generator_generate_chunk(&terrain->generator, &coords, blocks);
            nc__terrain_load_or_replace_chunk(terrain, &coords, blocks);
        }
    }
    terrain->timing_stats.loading_ms = (double)(SDL_GetTicksNS() - unloading_end) / 1000000.0;
    const uint64_t elapsed = SDL_GetTicksNS() - start;
    terrain->timing_stats.residency_ms = (double)elapsed / 1000000.0;
    terrain->prepare_budget_ns = elapsed < budget_ns ? budget_ns - elapsed : 0;
}

void nc_terrain_get_timing_stats(const nc_terrain_t* terrain, nc_terrain_timing_stats_t* stats) {
    *stats = terrain->timing_stats;
}

nc_terrain_t* nc_terrain_init(nc_renderer_t* renderer, nc_asset_manager_t* asset_manager) {
    nc_texture_baked_asset_t terrain_texture_assets[NC_COUNTOF(nc__terrain_textures)] = { 0 };

    nc_terrain_t* result = calloc(1, sizeof(*result));

    for (unsigned i = 0; i < NC_COUNTOF(terrain_texture_assets); i++) {
        if (!nc_asset_manager_get_texture_baked_asset(
                asset_manager,
                "novacube",
                nc__terrain_textures[i],
                NC_TEXTURE_TYPE_BLOCK,
                &terrain_texture_assets[i])) {
            goto error;
        }
    }

    result->texture_array = nc_renderer_create_texture_from_baked_assets(
            renderer,
            terrain_texture_assets,
            NC_COUNTOF(terrain_texture_assets),
            NC_TEXTURE_TYPE_BLOCK,
            true);
    if (!result->texture_array) {
        goto error;
    }

    if (!((result->block_registry = nc_block_registry_init()))) {
        goto error;
    }

    result->generator.noise_state = fnlCreateState();
    result->generator.noise_state.octaves = 3;
    result->generator.noise_state.fractal_type = FNL_FRACTAL_FBM;

    for (unsigned i = 0; i < NC_COUNTOF(terrain_texture_assets); i++) {
        nc_asset_manager_texture_baked_asset_fini(&terrain_texture_assets[i]);
    }
    return result;

error:
    for (unsigned i = 0; i < NC_COUNTOF(terrain_texture_assets); i++) {
        nc_asset_manager_texture_baked_asset_fini(&terrain_texture_assets[i]);
    }
    nc_terrain_fini(result, renderer);
    return NULL;
}

static bool nc__terrain_remesh(const nc_terrain_t* terrain, nc_renderer_t* renderer, nc_chunk_t* chunk) {
    const uint16_t* blocks[3][3][3];
    nc__terrain_get_neighborhood_blocks(chunk, blocks);
    const uint8_t* light_levels[3][3][3];
    for (int x = 0; x < 3; x++) {
        for (int y = 0; y < 3; y++) {
            for (int z = 0; z < 3; z++) {
                const nc_chunk_t* neighbor = chunk->neighbors[x][y][z];
                light_levels[x][y][z] = neighbor ? neighbor->light_levels : NULL;
            }
        }
    }

    return nc_mesher_upload_chunk(terrain->block_registry, renderer, chunk, blocks, light_levels);
}

bool nc_terrain_prepare_render(nc_terrain_t* terrain, nc_renderer_t* renderer) {
    const uint64_t prepare_start = SDL_GetTicksNS();
    const uint64_t deadline = UINT64_MAX - prepare_start < terrain->prepare_budget_ns
            ? UINT64_MAX
            : prepare_start + terrain->prepare_budget_ns;
    // Within a channel, every removal must finish before light spreads again; otherwise, light that's about to go dark
    // could refill the region and outlive its source.
    const bool lighting_is_done = nc__terrain_remove_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, deadline)
            && nc__terrain_remove_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, deadline)
            && nc__terrain_propagate_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_BLOCK, deadline)
            && nc__terrain_propagate_light(terrain, NC_TERRAIN_LIGHT_CHANNEL_SKY, deadline);
    const uint64_t lighting_end = SDL_GetTicksNS();
    terrain->timing_stats.lighting_ms = (double)(lighting_end - prepare_start) / 1000000.0;
    if (!lighting_is_done) {
        return true;
    }

    while (nc__terrain_stream_queue_count(&terrain->mesh_queue) && SDL_GetTicksNS() < deadline) {
        const vkm_ivec3 coords = nc__terrain_stream_queue_pop(&terrain->mesh_queue);
        nc_chunk_t* chunk = nc__terrain_get_chunk(terrain, &coords);
        if (!chunk) {
            continue;
        }
        if (!(chunk->flags & NC_CHUNK_MESH_PENDING_BIT)) {
            continue;
        }
        chunk->flags &= ~NC_CHUNK_MESH_PENDING_BIT;
        if (nc__terrain_chunk_awaits_neighbors(terrain, chunk)) {
            chunk->flags |= NC_CHUNK_MESH_DEFERRED_BIT;
            continue;
        }
        if (!nc__terrain_remesh(terrain, renderer, chunk)) {
            return false;
        }
    }
    terrain->timing_stats.meshing_ms = (double)(SDL_GetTicksNS() - lighting_end) / 1000000.0;

    return true;
}

static nc__terrain_frustum_plane_t nc__terrain_make_frustum_plane(
    const float x,
    const float y,
    const float z,
    const float distance
) {
    const float half_chunk_size = (float)NC_CHUNK_SIZE * 0.5f;
    return (nc__terrain_frustum_plane_t){
        .x = x,
        .y = y,
        .z = z,
        .distance = distance,
        .aabb_radius = half_chunk_size * (vkm_abs(x) + vkm_abs(y) + vkm_abs(z)),
    };
}

static bool nc__terrain_chunk_is_outside_frustum(const nc__terrain_frustum_plane_t planes[6], const vkm_vec3* center) {
    for (int i = 0; i < 6; i++) {
        const nc__terrain_frustum_plane_t* plane = &planes[i];
        if (plane->x * center->x + plane->y * center->y + plane->z * center->z
                + plane->distance + plane->aabb_radius < 0.0f) {
            return true;
        }
    }

    return false;
}

void nc_terrain_get_chunk_draws(
    const nc_terrain_t* terrain,
    const vkm_mat4* view_projection,
    nc_renderer_chunk_draw_vec* opaque,
    nc_renderer_chunk_draw_vec* transparent,
    nc_terrain_rendering_stats_t* stats
) {
    const nc__terrain_frustum_plane_t planes[6] = {
        nc__terrain_make_frustum_plane(
                view_projection->m03 + view_projection->m00,
                view_projection->m13 + view_projection->m10,
                view_projection->m23 + view_projection->m20,
                view_projection->m33 + view_projection->m30),
        nc__terrain_make_frustum_plane(
                view_projection->m03 - view_projection->m00,
                view_projection->m13 - view_projection->m10,
                view_projection->m23 - view_projection->m20,
                view_projection->m33 - view_projection->m30),
        nc__terrain_make_frustum_plane(
                view_projection->m03 + view_projection->m01,
                view_projection->m13 + view_projection->m11,
                view_projection->m23 + view_projection->m21,
                view_projection->m33 + view_projection->m31),
        nc__terrain_make_frustum_plane(
                view_projection->m03 - view_projection->m01,
                view_projection->m13 - view_projection->m11,
                view_projection->m23 - view_projection->m21,
                view_projection->m33 - view_projection->m31),
        nc__terrain_make_frustum_plane(
                view_projection->m02,
                view_projection->m12,
                view_projection->m22,
                view_projection->m32),
        nc__terrain_make_frustum_plane(
                view_projection->m03 - view_projection->m02,
                view_projection->m13 - view_projection->m12,
                view_projection->m23 - view_projection->m22,
                view_projection->m33 - view_projection->m32),
    };

    // Keep this struct in cache by using a local variable.
    nc_terrain_rendering_stats_t culling_stats = { 0 };
    nc__terrain_chunk_map_iter_t it = nc__terrain_chunk_map_iter(&terrain->chunks);
    while (nc__terrain_chunk_map_next(&it)) {
        const nc_chunk_t* chunk = *it.value;
        culling_stats.loaded_chunk_count++;
        if (chunk->opaque_quad_count == 0 && chunk->transparent_quad_count == 0) {
            culling_stats.empty_chunk_count++;
            continue;
        }

        const vkm_ivec3 block_coords = { {
            chunk->coords.x * NC_CHUNK_SIZE,
            chunk->coords.y * NC_CHUNK_SIZE,
            chunk->coords.z * NC_CHUNK_SIZE,
        } };
        const float half_chunk_size = (float)NC_CHUNK_SIZE * 0.5f;
        const vkm_vec3 center = { {
            (float)block_coords.x + half_chunk_size,
            (float)block_coords.y + half_chunk_size,
            (float)block_coords.z + half_chunk_size,
        } };

        culling_stats.total_opaque_quads_count += chunk->opaque_quad_count;
        culling_stats.total_transparent_quads_count += chunk->transparent_quad_count;
        if (nc__terrain_chunk_is_outside_frustum(planes, &center)) {
            culling_stats.culled_chunk_count++;
            culling_stats.culled_opaque_quads_count += chunk->opaque_quad_count;
            culling_stats.culled_transparent_quads_count += chunk->transparent_quad_count;
            continue;
        }

        if (chunk->opaque_quad_count) {
            nc_renderer_chunk_draw_vec_append(opaque, (nc_renderer_chunk_draw_t){
                .mesh = chunk->mesh,
                .position = { {
                    .x = (float)block_coords.x,
                    .y = (float)block_coords.y,
                    .z = (float)block_coords.z,
                } },
            });
            culling_stats.opaque_drawn_chunk_count++;
        }

        if (chunk->transparent_quad_count) {
            nc_renderer_chunk_draw_vec_append(transparent, (nc_renderer_chunk_draw_t){
                .mesh = chunk->mesh,
                .position = { {
                    .x = (float)block_coords.x,
                    .y = (float)block_coords.y,
                    .z = (float)block_coords.z,
                } },
            });
            culling_stats.transparent_drawn_chunk_count++;
        }
    }

    *stats = culling_stats;
}

nc_renderer_texture_t* nc_terrain_get_textures(const nc_terrain_t* terrain) {
    return terrain->texture_array;
}

static float nc__terrain_initial_t_max(
    const float origin,
    const int32_t block,
    const float direction,
    const int step
) {
    if (step > 0) {
        return (float)(((double)block + 1.0 - origin) / direction);
    }
    if (step < 0) {
        return (float)((origin - (double)block) / -direction);
    }

    return FLT_MAX;
}

static bool nc__terrain_step_raycast_axis(int32_t* coord, const int step) {
    if ((step > 0 && *coord == INT32_MAX) || (step < 0 && *coord == INT32_MIN)) {
        return false;
    }

    *coord += step;
    return true;
}

// Amanatides/Woo grid traversal.
bool nc_terrain_raycast(
    const nc_terrain_t* terrain,
    const nc_camera_t* camera,
    const float max_distance,
    nc_terrain_raycast_hit_t* hit
) {
    vkm_vec3 direction;
    vkm_vec3 right;
    vkm_vec3 up;
    nc_camera_get_basis(camera, &direction, &right, &up);

    vkm_ivec3 block_position;
    if (!nc_world_position_coord_to_block_coord(camera->position.x, &block_position.x)
            || !nc_world_position_coord_to_block_coord(camera->position.y, &block_position.y)
            || !nc_world_position_coord_to_block_coord(camera->position.z, &block_position.z)) {
        return false;
    }

    const vkm_bvec3 step = { {
        direction.x > 0.0f ? 1 : direction.x < 0.0f ? -1 : 0,
        direction.y > 0.0f ? 1 : direction.y < 0.0f ? -1 : 0,
        direction.z > 0.0f ? 1 : direction.z < 0.0f ? -1 : 0,
    } };

    const vkm_vec3 t_delta = { {
        step.x ? vkm_abs(1.0f / direction.x) : FLT_MAX,
        step.y ? vkm_abs(1.0f / direction.y) : FLT_MAX,
        step.z ? vkm_abs(1.0f / direction.z) : FLT_MAX,
    } };

    vkm_vec3 t_max = { {
        nc__terrain_initial_t_max(camera->position.x, block_position.x, direction.x, step.x),
        nc__terrain_initial_t_max(camera->position.y, block_position.y, direction.y, step.y),
        nc__terrain_initial_t_max(camera->position.z, block_position.z, direction.z, step.z),
    } };

    float distance = 0.0f;
    vkm_bvec3 normal = { 0 };
    while (distance <= max_distance) {
        uint16_t block;
        if (nc_terrain_get_block(terrain, &block_position, &block) && block != 0) {
            *hit = (nc_terrain_raycast_hit_t){
                .block_position = block_position,
                .normal = normal,
                .distance = distance,
            };
            return true;
        }

        if (t_max.x <= t_max.y && t_max.x <= t_max.z) {
            if (t_max.x > max_distance) {
                break;
            }
            if (!nc__terrain_step_raycast_axis(&block_position.x, step.x)) {
                break;
            }
            distance = t_max.x;
            t_max.x += t_delta.x;
            normal = (vkm_bvec3){ { (int8_t)-step.x, 0, 0 } };
        } else if (t_max.y <= t_max.z) {
            if (t_max.y > max_distance) {
                break;
            }
            if (!nc__terrain_step_raycast_axis(&block_position.y, step.y)) {
                break;
            }
            distance = t_max.y;
            t_max.y += t_delta.y;
            normal = (vkm_bvec3){ { 0, (int8_t)-step.y, 0 } };
        } else {
            if (t_max.z > max_distance) {
                break;
            }
            if (!nc__terrain_step_raycast_axis(&block_position.z, step.z)) {
                break;
            }
            distance = t_max.z;
            t_max.z += t_delta.z;
            normal = (vkm_bvec3){ { 0, 0, (int8_t)-step.z } };
        }
    }

    return false;
}

void nc_terrain_get_block_highlight_draw(
    const nc_terrain_t* terrain,
    const float time,
    const nc_camera_t* camera,
    nc_renderer_block_highlight_draw_t* draw
) {
    nc_terrain_raycast_hit_t hit;
    if (!nc_terrain_raycast(terrain, camera, NC_TERRAIN_MAX_BLOCK_MODIFICATION_DISTANCE, &hit)) {
        *draw = (nc_renderer_block_highlight_draw_t){
            .shown = false,
        };
        return;
    }

    *draw = (nc_renderer_block_highlight_draw_t){
        .position = { { (float)hit.block_position.x, (float)hit.block_position.y, (float)hit.block_position.z } },
        .normal = { { hit.normal.x, hit.normal.y, hit.normal.z } },
        .time = time,
        .shown = true,
    };
}

void nc_terrain_set_block(nc_terrain_t* terrain, const vkm_ivec3* block_coords, nc_block_type_t new_block) {
    if (new_block <= NC_BLOCK_TYPE_COUNT) {
        nc__terrain_set_world_block(terrain, block_coords, new_block);
    }
}

void nc_terrain_entity_set_block(nc_terrain_t* terrain, const nc_camera_t* camera, nc_block_type_t new_block) {
    nc_terrain_raycast_hit_t hit;
    if (!nc_terrain_raycast(terrain, camera, NC_TERRAIN_MAX_BLOCK_MODIFICATION_DISTANCE, &hit)) {
        return;
    }

    if (new_block == NC_BLOCK_TYPE_AIR) {
        nc__terrain_set_world_block(terrain, &hit.block_position, 0);
    } else if (new_block <= NC_BLOCK_TYPE_COUNT && !nc__terrain_normal_is_zero(hit.normal)) {
        vkm_ivec3 placement_position;
        if (nc_block_offset_coords(hit.block_position, hit.normal, &placement_position)) {
            nc__terrain_set_world_block(terrain, &placement_position, new_block);
        }
    }
}

int32_t nc_terrain_get_top_light_blocking_block(const nc_terrain_t* terrain, const vkm_ivec2 block_column_coords) {
    vkm_ivec2 chunk_column_coords;
    nc_block_column_to_chunk_column_coords(&block_column_coords, &chunk_column_coords);
    const nc_chunk_column_t* column = nc__terrain_get_chunk_column(terrain, chunk_column_coords);
    if (!column) {
        return INT32_MIN;
    }

    vkm_ivec2 local_coords;
    nc_block_column_to_chunk_local_coords(&block_column_coords, &chunk_column_coords, &local_coords);
    const int column_index = NC_CHUNK_COLUMN_COORDS_TO_INDEX(local_coords.x, local_coords.y);

    return column->top_light_blocking_blocks[column_index];
}

void nc_terrain_fini(nc_terrain_t* terrain, nc_renderer_t* renderer) {
    if (!terrain) {
        return;
    }

    nc__terrain_chunk_map_iter_t it = nc__terrain_chunk_map_iter(&terrain->chunks);
    while (nc__terrain_chunk_map_next(&it)) {
        nc_chunk_fini(renderer, *it.value);
    }
    nc__terrain_chunk_map_fini(&terrain->chunks);

    nc__terrain_chunk_column_map_iter_t column_it = nc__terrain_chunk_column_map_iter(&terrain->chunk_columns);
    while (nc__terrain_chunk_column_map_next(&column_it)) {
        nc_chunk_column_fini(*column_it.value);
    }
    nc__terrain_chunk_column_map_fini(&terrain->chunk_columns);
    for (int i = 0; i < NC_TERRAIN_LIGHT_CHANNEL_COUNT; i++) {
        nc__terrain_light_queue_fini(&terrain->light_removal_queues[i]);
        nc__terrain_light_queue_fini(&terrain->light_queues[i]);
    }

    nc_block_registry_fini(terrain->block_registry);
    nc_renderer_destroy_texture(renderer, terrain->texture_array);
    nc__terrain_stream_queue_fini(&terrain->load_queue);
    nc__terrain_stream_queue_fini(&terrain->unload_queue);
    nc__terrain_stream_queue_fini(&terrain->mesh_queue);

    free(terrain);
}
