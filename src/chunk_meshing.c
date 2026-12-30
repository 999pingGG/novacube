// Based on https://github.com/TanTanDev/binary_greedy_mesher_demo

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <novacube/block.h>
#include <novacube/cvkm.h>
#include <novacube/intrinsics.h>
#include <novacube/macros.h>
#include <novacube/mesher.h>
#include <novacube/standard_functions.h>

static_assert(sizeof(nc_mesh_quad_t) == 8, "Packed chunk allocation requires 8-byte quads");
static_assert(sizeof(nc_mesh_face_data_t) == 8, "Packed chunk allocation requires 8-byte face data");

// The step from a block to the one its face looks at, by direction.
static const int8_t nc__chunk_direction_offsets[6][3] = {
    {  0, -1,  0 },
    {  0,  1,  0 },
    { -1,  0,  0 },
    {  1,  0,  0 },
    {  0,  0, -1 },
    {  0,  0,  1 },
};

// Which blocks of the padded chunk (the chunk plus the one-block border around it) are full, one bit per block. Face
// culling and ambient occlusion then become a handful of bitwise operations.
// Columns are indexed by padded [z][x], and bit y is the block at padded height y. One orientation is enough: faces
// along Y come from shifting a column, and faces along X and Z from comparing it with the columns next to it.
typedef struct nc__chunk_columns_t {
    uint32_t opaque[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE];
    uint32_t transparent[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE];
    // The blocks that are not full but still have something to draw, such as torches, whichever their pass is. They are
    // so rare that knowing where they are saves both passes from looking at every block. Nobody needs the ones in the
    // border, so these columns have no padding.
    uint16_t models[NC_CHUNK_SIZE][NC_CHUNK_SIZE];
} nc__chunk_columns_t;

static bool nc__chunk_block_is_full_for_pass(
    const nc_block_registry_t* block_registry,
    const uint16_t block_type,
    const bool transparent
) {
    const nc_block_t* block = nc_block_registry_get(block_registry, (nc_block_type_t)block_type);
    if (transparent != !!(block->flags & NC_BLOCK_FLAG_TRANSPARENT)) {
        return false;
    }

    const nc_block_model_t* model = nc_block_registry_get_model(block_registry, (nc_block_type_t)block_type);
    return (model->flags & NC_BLOCK_MODEL_FLAGS_FULL_BIT) != 0;
}

static uint16_t nc__chunk_get_block(const uint16_t* chunk_and_neighbors[3][3][3], int x, int y, int z) {
    x += NC_CHUNK_SIZE;
    y += NC_CHUNK_SIZE;
    z += NC_CHUNK_SIZE;

    const int x_chunk = x / NC_CHUNK_SIZE;
    const int y_chunk = y / NC_CHUNK_SIZE;
    const int z_chunk = z / NC_CHUNK_SIZE;

    x %= NC_CHUNK_SIZE;
    y %= NC_CHUNK_SIZE;
    z %= NC_CHUNK_SIZE;

    const uint16_t* chunk_data = chunk_and_neighbors[x_chunk][y_chunk][z_chunk];
    if (!chunk_data) {
        return 0;
    }

    return chunk_data[NC_CHUNK_COORDS_TO_INDEX(x, y, z)];
}

// Returns the neighbor that the chunk's outermost faces in this direction look at. NULL if it isn't loaded.
static const uint16_t* nc__chunk_get_facing_neighbor(
    const uint16_t* chunk_and_neighbors[3][3][3],
    const int direction
) {
    const int8_t* offset = nc__chunk_direction_offsets[direction];
    return chunk_and_neighbors[offset[0] + 1][offset[1] + 1][offset[2] + 1];
}

// Returns both kinds of light packed together, as they are stored.
static uint8_t nc__chunk_get_light(
    const uint8_t* light_levels_and_neighbors[3][3][3],
    int x,
    int y,
    int z,
    const uint8_t fallback
) {
    x += NC_CHUNK_SIZE;
    y += NC_CHUNK_SIZE;
    z += NC_CHUNK_SIZE;

    const int x_chunk = x / NC_CHUNK_SIZE;
    const int y_chunk = y / NC_CHUNK_SIZE;
    const int z_chunk = z / NC_CHUNK_SIZE;
    x %= NC_CHUNK_SIZE;
    y %= NC_CHUNK_SIZE;
    z %= NC_CHUNK_SIZE;

    const uint8_t* chunk_data = light_levels_and_neighbors[x_chunk][y_chunk][z_chunk];
    if (!chunk_data) {
        return fallback;
    }

    return chunk_data[NC_CHUNK_COORDS_TO_INDEX(x, y, z)];
}

// The 3x3 blocks in front of a face, as steps along the x and y of its quad. Sample 4 is right in front of the face.
static const int8_t nc__chunk_face_sample_offsets[9][2] = {
    { -1, -1 }, { -1,  0 }, { -1,  1 },
    {  0, -1 }, {  0,  0 }, {  0,  1 },
    {  1, -1 }, {  1,  0 }, {  1,  1 },
};

// The steps that the x and y of a quad take in the chunk, by direction. See nc__quad_position_to_block_coords.
static const int8_t nc__chunk_quad_axes[6][2][3] = {
    { { 1, 0, 0 }, { 0, 0, 1 } }, // down
    { { 1, 0, 0 }, { 0, 0, 1 } }, // up
    { { 0, 0, 1 }, { 0, 1, 0 } }, // left
    { { 0, 0, 1 }, { 0, 1, 0 } }, // right
    { { 1, 0, 0 }, { 0, 1, 0 } }, // back (-z)
    { { 1, 0, 0 }, { 0, 1, 0 } }, // front (+z)
};

// Bit i of the result is set if sample i is solid.
static uint16_t nc__chunk_build_face_ao_mask(
    const uint32_t columns[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE],
    const int direction,
    int x,
    int y,
    int z
) {
    // Shift into the padded chunk coordinates so chunk-edge AO can hit neighbour chunks too.
    x += nc__chunk_direction_offsets[direction][0] + 1;
    y += nc__chunk_direction_offsets[direction][1] + 1;
    z += nc__chunk_direction_offsets[direction][2] + 1;

    uint32_t result = 0;
    if (direction < 2) {
        // The samples lie flat, so each of them comes from a different column.
        for (int i = 0; i < 3; i++) {
            result |= (columns[z - 1][x - 1 + i] >> y & 1) << (i * 3);
            result |= (columns[z    ][x - 1 + i] >> y & 1) << (i * 3 + 1);
            result |= (columns[z + 1][x - 1 + i] >> y & 1) << (i * 3 + 2);
        }
    } else {
        // The samples stand upright, so every three of them are consecutive bits of the same column.
        const int step_x = nc__chunk_quad_axes[direction][0][0];
        const int step_z = nc__chunk_quad_axes[direction][0][2];
        result = (columns[z - step_z][x - step_x] >> (y - 1) & 7)
                | (columns[z][x] >> (y - 1) & 7) << 3
                | (columns[z + step_z][x + step_x] >> (y - 1) & 7) << 6;
    }
    return (uint16_t)result;
}

static uint8_t nc__chunk_corner_ambient_occlusion(
    const uint16_t ao_mask,
    const int side_0_bit,
    const int corner_bit,
    const int side_1_bit
) {
    const bool side_0 = (ao_mask >> side_0_bit & 1) != 0;
    const bool corner = (ao_mask >> corner_bit & 1) != 0;
    const bool side_1 = (ao_mask >> side_1_bit & 1) != 0;

    // Once both blocks sharing the vertex are solid, the diagonal cannot make that corner any more exposed.
    return side_0 && side_1 ? 3 : (uint8_t)(side_0 + corner + side_1);
}

static uint8_t nc__chunk_pack_face_ambient_occlusion(const uint16_t ao_mask) {
    const uint8_t corner_0 = nc__chunk_corner_ambient_occlusion(ao_mask, 1, 0, 3);
    const uint8_t corner_1 = nc__chunk_corner_ambient_occlusion(ao_mask, 3, 6, 7);
    const uint8_t corner_2 = nc__chunk_corner_ambient_occlusion(ao_mask, 7, 8, 5);
    const uint8_t corner_3 = nc__chunk_corner_ambient_occlusion(ao_mask, 5, 2, 1);

    return (uint8_t)(corner_0 | corner_1 << 2 | corner_2 << 4 | corner_3 << 6);
}

// Averages the light that reaches a corner, for both kinds of light at once: every sample, and the result, has the
// block light at bit 0 and the sky light at bit 16. That leaves enough room above each one to add and multiply them
// together.
static uint32_t nc__chunk_corner_light(
    const uint32_t light_samples[9],
    const uint16_t ao_mask,
    const int side_0_bit,
    const int corner_bit,
    const int side_1_bit
) {
    const bool side_0 = (ao_mask >> side_0_bit & 1) != 0;
    const bool corner = (ao_mask >> corner_bit & 1) != 0;
    const bool side_1 = (ao_mask >> side_1_bit & 1) != 0;

    uint32_t light_sum = light_samples[4];
    int sample_count = 1;
    if (!side_0) {
        light_sum += light_samples[side_0_bit];
        sample_count++;
    }
    if (!side_1) {
        light_sum += light_samples[side_1_bit];
        sample_count++;
    }
    if (!corner && !(side_0 && side_1)) {
        light_sum += light_samples[corner_bit];
        sample_count++;
    }

    // Same as (light_sum + sample_count / 2) / sample_count, but multiplying by 256 / sample_count (rounded up) and
    // then dividing by 256 works on both halves without mixing them, and is faster. A sum never goes over 15 * 4 + 2,
    // which is small enough for the result to be exact and for the product to fit in 16 bits.
    static const uint16_t reciprocals[5] = { 0, 256, 128, 86, 64 };
    const uint32_t rounding = (uint32_t)(sample_count / 2) * 0x10001;
    return (light_sum + rounding) * reciprocals[sample_count] >> 8 & 0xf000f;
}

static uint16_t nc__chunk_uniform_face_light(const uint8_t light) {
    NC_ASSERT(light <= 15);
    return (uint16_t)(light * 0x1111);
}

// Reads the light of the 3x3 blocks in front of a face. The ones in unloaded chunks get the light of the block right in
// front of the face, or darkness if that one isn't loaded either.
static void nc__chunk_sample_face_light(
    const uint8_t* light_levels_and_neighbors[3][3][3],
    const int direction,
    int x,
    int y,
    int z,
    uint8_t light_samples[9]
) {
    x += nc__chunk_direction_offsets[direction][0];
    y += nc__chunk_direction_offsets[direction][1];
    z += nc__chunk_direction_offsets[direction][2];
    const int8_t* x_axis = nc__chunk_quad_axes[direction][0];
    const int8_t* y_axis = nc__chunk_quad_axes[direction][1];

    // Unless the face is at the edge of its plane, all the samples come from the same chunk, so look it up only once.
    const int quad_x = x_axis[0] ? x : z;
    const int quad_y = y_axis[1] ? y : z;
    if (quad_x > 0 && quad_x < NC_CHUNK_SIZE - 1 && quad_y > 0 && quad_y < NC_CHUNK_SIZE - 1) {
        const uint8_t* light_levels = light_levels_and_neighbors
                [(x + NC_CHUNK_SIZE) / NC_CHUNK_SIZE]
                [(y + NC_CHUNK_SIZE) / NC_CHUNK_SIZE]
                [(z + NC_CHUNK_SIZE) / NC_CHUNK_SIZE];
        if (!light_levels) {
            memset(light_samples, 0, 9);
            return;
        }
        const uint8_t* center = &light_levels[NC_CHUNK_COORDS_TO_INDEX(
                x & (NC_CHUNK_SIZE - 1),
                y & (NC_CHUNK_SIZE - 1),
                z & (NC_CHUNK_SIZE - 1))];
        const int x_step = NC_CHUNK_COORDS_TO_INDEX(x_axis[0], x_axis[1], x_axis[2]);
        const int y_step = NC_CHUNK_COORDS_TO_INDEX(y_axis[0], y_axis[1], y_axis[2]);
        for (int i = 0; i < 3; i++) {
            const uint8_t* line = center + (i - 1) * x_step;
            light_samples[i * 3] = line[-y_step];
            light_samples[i * 3 + 1] = line[0];
            light_samples[i * 3 + 2] = line[y_step];
        }
        return;
    }

    const uint8_t center_light = nc__chunk_get_light(light_levels_and_neighbors, x, y, z, 0);
    for (int i = 0; i < (int)NC_COUNTOF(nc__chunk_face_sample_offsets); i++) {
        const int offset_x = nc__chunk_face_sample_offsets[i][0];
        const int offset_y = nc__chunk_face_sample_offsets[i][1];
        light_samples[i] = nc__chunk_get_light(
                light_levels_and_neighbors,
                x + offset_x * x_axis[0] + offset_y * y_axis[0],
                y + offset_x * x_axis[1] + offset_y * y_axis[1],
                z + offset_x * x_axis[2] + offset_y * y_axis[2],
                center_light);
    }
}

static void nc__chunk_compute_face_light(
    const uint8_t* light_levels_and_neighbors[3][3][3],
    const uint16_t ao_mask,
    const int direction,
    const int x,
    const int y,
    const int z,
    uint16_t* block_light,
    uint16_t* sky_light
) {
    uint8_t packed_samples[9];
    nc__chunk_sample_face_light(light_levels_and_neighbors, direction, x, y, z, packed_samples);

    // Out in the open, all the samples tend to be the same, and so is any average of them.
    uint8_t differences = 0;
    for (int i = 0; i < 9; i++) {
        differences |= packed_samples[i] ^ packed_samples[4];
    }
    if (!differences) {
        *block_light = nc__chunk_uniform_face_light(packed_samples[4] & 0xf);
        *sky_light = nc__chunk_uniform_face_light(packed_samples[4] >> 4);
        return;
    }

    uint32_t light_samples[9];
    for (int i = 0; i < 9; i++) {
        light_samples[i] = (packed_samples[i] & 0xf) | (uint32_t)(packed_samples[i] >> 4) << 16;
    }

    const uint32_t corners = nc__chunk_corner_light(light_samples, ao_mask, 1, 0, 3)
            | nc__chunk_corner_light(light_samples, ao_mask, 3, 6, 7) << 4
            | nc__chunk_corner_light(light_samples, ao_mask, 7, 8, 5) << 8
            | nc__chunk_corner_light(light_samples, ao_mask, 5, 2, 1) << 12;
    *block_light = (uint16_t)corners;
    *sky_light = (uint16_t)(corners >> 16);
}

static void nc__chunk_compute_face_data(
    const nc_block_t* block,
    const uint8_t* light_levels_and_neighbors[3][3][3],
    const uint32_t opaque_columns[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE],
    const int direction,
    const int x,
    const int y,
    const int z,
    nc_mesh_face_data_t* result
) {
    const uint16_t ao_mask = nc__chunk_build_face_ao_mask(opaque_columns, direction, x, y, z);
    *result = (nc_mesh_face_data_t){ .texture_layer = block->texture_array_layers[direction] };
    nc__chunk_compute_face_light(
            light_levels_and_neighbors,
            ao_mask,
            direction,
            x,
            y,
            z,
            &result->block_light,
            &result->sky_light);
    if (block->light_emission) {
        result->block_light = nc__chunk_uniform_face_light(block->light_emission);
    } else {
        result->ambient_occlusion = nc__chunk_pack_face_ambient_occlusion(ao_mask);
    }
}

static vkm_ubvec3 nc__world_to_sample_coords(const int direction, const int plane, const int x, const int y) {
    switch (direction) {
        case 0:
            // down
            return (vkm_ubvec3){ { (uint8_t)x,           (uint8_t)plane,       (uint8_t)y           } };
        case 1:
            // up
            return (vkm_ubvec3){ { (uint8_t)x,           (uint8_t)(plane + 1), (uint8_t)y           } };
        case 2:
            // left
            return (vkm_ubvec3){ { (uint8_t)plane,       (uint8_t)y,           (uint8_t)x           } };
        case 3:
            // right
            return (vkm_ubvec3){ { (uint8_t)(plane + 1), (uint8_t)y,           (uint8_t)x           } };
        case 4:
            // back (-z)
            return (vkm_ubvec3){ { (uint8_t)x,           (uint8_t)y,           (uint8_t)plane       } };
        case 5:
            // front (+z)
            return (vkm_ubvec3){ { (uint8_t)x,           (uint8_t)y,           (uint8_t)(plane + 1) } };
        default:
            NC_ASSERT(false);
            return CVKM_UBVEC3_ZERO;
    }
}

static vkm_ubvec3 nc__quad_position_to_block_coords(const int direction, const int plane, const int x, const int y) {
    switch (direction) {
        case 0:
        case 1:
            return (vkm_ubvec3){ { (uint8_t)x,     (uint8_t)plane, (uint8_t)y     } };
        case 2:
        case 3:
            return (vkm_ubvec3){ { (uint8_t)plane, (uint8_t)y,     (uint8_t)x     } };
        case 4:
        case 5:
            return (vkm_ubvec3){ { (uint8_t)x,     (uint8_t)y,     (uint8_t)plane } };
        default:
            NC_ASSERT(false);
            return CVKM_UBVEC3_ZERO;
    }
}

// Both passes need the opaque columns, because opaque blocks also hide and shade transparent faces. So the columns are
// built once per chunk and shared: letting each pass build its own would read all the blocks twice.
static void nc__chunk_build_columns(
    const nc_block_registry_t* block_registry,
    const uint16_t* chunk_and_neighbors[3][3][3],
    nc__chunk_columns_t* columns
) {
    // Looking up flags and models is too slow to do for every block, so do it only once per block type. The three kinds
    // of columns are 18 bits tall, so they fit one after another in 64 bits, and a single OR below updates them all.
    enum {
        TRANSPARENT_SHIFT = NC_PADDED_CHUNK_SIZE,
        MODELS_SHIFT = NC_PADDED_CHUNK_SIZE * 2,
        COLUMN_MASK = (1 << NC_PADDED_CHUNK_SIZE) - 1,
    };
    static_assert(NC_PADDED_CHUNK_SIZE * 3 <= 64, "The three kinds of columns must fit in 64 bits");
    uint64_t bits_by_type[NC_BLOCK_TYPE_COUNT + 1];
    for (int type = 0; type <= NC_BLOCK_TYPE_COUNT; type++) {
        const nc_block_model_t* model = nc_block_registry_get_model(block_registry, (nc_block_type_t)type);
        const bool is_partial = !(model->flags & NC_BLOCK_MODEL_FLAGS_FULL_BIT) && model->quads.count;
        bits_by_type[type] =
                (uint64_t)nc__chunk_block_is_full_for_pass(block_registry, (uint16_t)type, false)
                | (uint64_t)nc__chunk_block_is_full_for_pass(block_registry, (uint16_t)type, true) << TRANSPARENT_SHIFT
                | (uint64_t)is_partial << MODELS_SHIFT;
    }

    // The part of the previous, middle and next chunk along any axis that falls inside the padded chunk, in that
    // chunk's local coordinates, and what to add to them to get padded coordinates. Going chunk by chunk means that
    // the neighbors are looked up 27 times, instead of once per block.
    static const struct {
        int first;
        int last;
        int to_padded;
    } spans[3] = {
        { NC_CHUNK_SIZE - 1, NC_CHUNK_SIZE - 1, 1 - NC_CHUNK_SIZE },
        { 0,                 NC_CHUNK_SIZE - 1, 1                 },
        { 0,                 0,                 1 + NC_CHUNK_SIZE },
    };

    uint64_t merged[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE] = { 0 };
    for (int i = 0; i < 27; i++) {
        const int x_chunk = i / 9;
        const int y_chunk = i / 3 % 3;
        const int z_chunk = i % 3;
        const uint16_t* blocks = chunk_and_neighbors[x_chunk][y_chunk][z_chunk];
        if (!blocks) {
            continue; // Unloaded chunks count as air, which is never full.
        }

        const int first_x = spans[x_chunk].first;
        const int first_y = spans[y_chunk].first;
        const int first_z = spans[z_chunk].first;
        const int last_y = spans[y_chunk].last;
        const int last_z = spans[z_chunk].last;
        const int width = spans[x_chunk].last - first_x + 1;
        for (int z = first_z; z <= last_z; z++) {
            uint64_t* merged_row = &merged[z + spans[z_chunk].to_padded][first_x + spans[x_chunk].to_padded];
            for (int y = first_y; y <= last_y; y++) {
                const uint16_t* block_row = &blocks[NC_CHUNK_COORDS_TO_INDEX(first_x, y, z)];
                const int padded_y = y + spans[y_chunk].to_padded;
                for (int x = 0; x < width; x++) {
                    NC_ASSERT(block_row[x] <= NC_BLOCK_TYPE_COUNT);
                    merged_row[x] |= bits_by_type[block_row[x]] << padded_y;
                }
            }
        }
    }

    for (int z = 0; z < NC_PADDED_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_PADDED_CHUNK_SIZE; x++) {
            columns->opaque[z][x] = (uint32_t)(merged[z][x] & COLUMN_MASK);
            columns->transparent[z][x] = (uint32_t)(merged[z][x] >> TRANSPARENT_SHIFT & COLUMN_MASK);
        }
    }
    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            // The extra shift and the cast throw away the padding at both ends.
            columns->models[z][x] = (uint16_t)(merged[z + 1][x + 1] >> (MODELS_SHIFT + 1));
        }
    }
}

// Adds the blocks that are not full, such as torches. Their models are copied as they are, not greedy-meshed.
// This is an optimization opportunity to cull hidden faces.
static void nc__chunk_add_models(
    const nc_block_registry_t* block_registry,
    const uint16_t* chunk,
    const uint8_t* light_levels_and_neighbors[3][3][3],
    const nc__chunk_columns_t* columns,
    nc_mesh_quad_vec* quads_result,
    nc_mesh_face_data_vec* face_data_result,
    const bool transparent
) {
    const nc_block_t* blocks = nc_block_registry_get_blocks(block_registry);

    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        const uint16_t* model_columns = columns->models[z];
        uint32_t rows = 0;
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            rows |= model_columns[x];
        }

        // Only visit the heights where there is some model.
        for (; rows != 0; rows &= rows - 1) {
            const int y = (int)nc__u32_trailing_zeroes(rows);
            for (int x = 0; x < NC_CHUNK_SIZE; x++) {
                if (!(model_columns[x] >> y & 1)) {
                    continue;
                }

                const nc_block_type_t block_type = (nc_block_type_t)chunk[NC_CHUNK_COORDS_TO_INDEX(x, y, z)];
                const nc_block_t* block = &blocks[block_type];
                if (transparent != !!(block->flags & NC_BLOCK_FLAG_TRANSPARENT)) {
                    continue;
                }

                if (!quads_result->capacity) {
                    // Some capacity that can help reduce the allocations done without wasting too much memory,
                    // hopefully.
                    nc_mesh_quad_vec_reserve(quads_result, 512);
                    nc_mesh_face_data_vec_reserve(face_data_result, 512);
                }

                const nc_block_model_t* model = nc_block_registry_get_model(block_registry, block_type);
                nc_mesh_quad_t* new_quad = memcpy(
                        nc_mesh_quad_vec_grow(quads_result, model->quads.count),
                        model->quads.array,
                        (size_t)model->quads.count * sizeof(nc_mesh_quad_t));

                for (int direction = 1; direction < 6; direction++) {
                    NC_ASSERT(model->direction_offsets[direction] >= model->direction_offsets[direction - 1]);
                }
                NC_ASSERT(model->direction_offsets[5] >= 0);
                NC_ASSERT((uint32_t)model->direction_offsets[5] == model->quads.count);

                nc_mesh_face_data_t* face_data = nc_mesh_face_data_vec_grow(face_data_result, 6);
                int face_data_offset = (int)(face_data - face_data_result->array);
                int offset = 0;
                for (int direction = 0; direction < 6; direction++, face_data_offset++) {
                    nc__chunk_compute_face_data(
                            block,
                            light_levels_and_neighbors,
                            columns->opaque,
                            direction,
                            x,
                            y,
                            z,
                            &face_data[direction]);

                    const int quads_in_direction = model->direction_offsets[direction] - offset;
                    offset = model->direction_offsets[direction];
                    for (int i = 0; i < quads_in_direction; i++) {
                        new_quad->face_data_offset = (uint16_t)face_data_offset;

                        const vkm_ubvec3 position_offset = nc__quad_position_to_block_coords(
                                new_quad->direction,
                                z,
                                x,
                                y);
                        new_quad->quad.x += (uint8_t)(position_offset.x << 3);
                        new_quad->quad.y += (uint8_t)(position_offset.y << 3);
                        new_quad->plane += (uint8_t)(position_offset.z << 3);
                        new_quad++;
                    }
                }
            }
        }
    }
}

// Faces against unloaded neighbors (NULL) are left out.
// TODO: Can we compute both opaque and transparent meshes at once?
static void nc__chunk_compute_mesh(
    const nc_block_registry_t* block_registry,
    const uint16_t* chunk_and_neighbors[3][3][3],
    const uint8_t* light_levels_and_neighbors[3][3][3],
    const nc__chunk_columns_t* columns,
    nc_mesh_quad_vec* quads_result,
    nc_mesh_face_data_vec* face_data_result,
    const bool transparent
) {
    *quads_result = (nc_mesh_quad_vec){ 0 };
    *face_data_result = (nc_mesh_face_data_vec){ 0 };

    const uint16_t* chunk = chunk_and_neighbors[1][1][1];
    NC_ASSERT(chunk);

    nc__chunk_add_models(
            block_registry,
            chunk,
            light_levels_and_neighbors,
            columns,
            quads_result,
            face_data_result,
            transparent);

    uint32_t full_blocks = 0;
    for (int z = 1; z <= NC_CHUNK_SIZE; z++) {
        for (int x = 1; x <= NC_CHUNK_SIZE; x++) {
            full_blocks |= transparent ? columns->transparent[z][x] : columns->opaque[z][x];
        }
    }
    // Skip the padding.
    if (!(full_blocks >> 1 & UINT16_MAX)) {
        return; // Many chunks have no water at all, for example.
    }

    // Face culling. Build a binary plane for every direction and position along its axis, for the greedy mesher to
    // slice. Rows and bits are the quad's x and y, see nc__quad_position_to_block_coords.
    uint16_t planes[6][NC_CHUNK_SIZE][NC_CHUNK_SIZE] = { 0 };
    // Which planes have any face, one bit per position along the axis. Most of them are empty.
    uint32_t used_planes[6] = { 0 };

    // Opaque blocks are only covered by other opaque ones. Transparent blocks are covered by any full block: faces
    // against opaque ones can never contribute, and removing them makes the remaining transparent boundaries safe to
    // render two-sided without coplanar transparent/opaque z-fighting.
    uint32_t covering[NC_PADDED_CHUNK_SIZE][NC_PADDED_CHUNK_SIZE];
    for (int z = 0; z < NC_PADDED_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_PADDED_CHUNK_SIZE; x++) {
            covering[z][x] = columns->opaque[z][x] | (transparent ? columns->transparent[z][x] : 0);
        }
    }

    for (int z = 0; z < NC_CHUNK_SIZE; z++) {
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            // Skip the padding.
            const int padded_z = z + 1;
            const int padded_x = x + 1;
            const uint32_t column = transparent
                    ? columns->transparent[padded_z][padded_x]
                    : columns->opaque[padded_z][padded_x];

            // The columns are already laid out like the planes perpendicular to X and Z. The shift and the cast throw
            // away the padding at both ends.
            planes[2][x][z] = (uint16_t)((column & ~covering[padded_z][padded_x - 1]) >> 1);
            planes[3][x][z] = (uint16_t)((column & ~covering[padded_z][padded_x + 1]) >> 1);
            planes[4][z][x] = (uint16_t)((column & ~covering[padded_z - 1][padded_x]) >> 1);
            planes[5][z][x] = (uint16_t)((column & ~covering[padded_z + 1][padded_x]) >> 1);
            used_planes[2] |= (uint32_t)(planes[2][x][z] != 0) << x;
            used_planes[3] |= (uint32_t)(planes[3][x][z] != 0) << x;
            used_planes[4] |= (uint32_t)(planes[4][z][x] != 0) << z;
            used_planes[5] |= (uint32_t)(planes[5][z][x] != 0) << z;

            // The planes perpendicular to Y take a single bit from each column instead, so scatter the faces one by
            // one.
            const uint32_t covering_column = covering[padded_z][padded_x];
            const uint16_t vertical_faces[2] = {
                (uint16_t)((column & ~(covering_column << 1)) >> 1),
                (uint16_t)((column & ~(covering_column >> 1)) >> 1),
            };
            for (int direction = 0; direction < 2; direction++) {
                uint32_t faces = vertical_faces[direction];
                used_planes[direction] |= faces;
                while (faces != 0) {
                    const uint32_t y = nc__u32_trailing_zeroes(faces);
                    // Clear the least significant set bit.
                    faces &= faces - 1;

                    planes[direction][y][x] |= (uint16_t)(1 << z);
                }
            }
        }
    }

    for (int direction = 0; direction < 6; direction++) {
        // Faces against the void never exist. An unloaded chunk is farther away than the loaded ones it touches, so
        // these faces look away from the player, and would be thrown away as soon as that chunk loads. They are not
        // cheap either: without this, every chunk at the edge of the loaded area would show its insides. The player can
        // stray a bit from the center of that area, so a few faces at its very tips could be missed. That's fine.
        if (!nc__chunk_get_facing_neighbor(chunk_and_neighbors, direction)) {
            used_planes[direction] &= ~((uint32_t)1 << (direction & 1 ? NC_CHUNK_SIZE - 1 : 0));
        }
    }

    // Know how many faces there are before adding any, because the vectors don't allocate more than what they are asked
    // for, so growing them face by face means a reallocation each time. Quads can't outnumber faces, but there tend to
    // be far fewer of them, so past some point it's better to reallocate than to waste memory.
    uint32_t face_count = 0;
    for (int direction = 0; direction < 6; direction++) {
        for (uint32_t remaining = used_planes[direction]; remaining != 0; remaining &= remaining - 1) {
            const uint16_t* rows = planes[direction][nc__u32_trailing_zeroes(remaining)];
            for (int row = 0; row < NC_CHUNK_SIZE; row++) {
                face_count += nc__u32_count_ones(rows[row]);
            }
        }
    }
    nc_mesh_quad_vec_reserve(quads_result, vkm_min(quads_result->count + face_count, 512));
    nc_mesh_face_data_vec_reserve(face_data_result, face_data_result->count + face_count);

    for (int direction = 0; direction < 6; direction++) {
        for (uint32_t remaining = used_planes[direction]; remaining != 0; remaining &= remaining - 1) {
            const int plane = (int)nc__u32_trailing_zeroes(remaining);
            nc_greedy_quad_t quads[128];
            int count;
            nc_mesher_mesh_binary_plane(planes[direction][plane], NC_CHUNK_SIZE, quads, &count);
            NC_ASSERT(count <= (int)NC_COUNTOF(quads));

            nc_mesh_quad_t* mesh_quads = nc_mesh_quad_vec_grow(quads_result, (uint32_t)count);
            for (int i = 0; i < count; i++) {
                const nc_greedy_quad_t quad = quads[i];
                mesh_quads[i] = (nc_mesh_quad_t){
                    .quad = {
                        .x = (uint8_t)(quad.x * NC_MESHER_BLOCK_MODEL_LENGTH),
                        .y = (uint8_t)(quad.y * NC_MESHER_BLOCK_MODEL_LENGTH),
                        .width = (uint8_t)(quad.width * NC_MESHER_BLOCK_MODEL_LENGTH),
                        .height = (uint8_t)(quad.height * NC_MESHER_BLOCK_MODEL_LENGTH),
                    },
                    .plane = (uint8_t)(
                            plane * NC_MESHER_BLOCK_MODEL_LENGTH
                            + (NC_MESHER_BLOCK_MODEL_LENGTH - 1) * (direction & 1)),
                    .direction = (uint8_t)direction,
                    .face_data_offset = (uint16_t)face_data_result->count,
                };

                for (int y = 0; y < quad.height; y++) {
                    for (int x = 0; x < quad.width; x++) {
                        const vkm_ubvec3 block_coords =
                            nc__quad_position_to_block_coords(direction, plane, quad.x + x, quad.y + y);
                        const int block_index = NC_CHUNK_COORDS_TO_INDEX(
                                block_coords.x,
                                block_coords.y,
                                block_coords.z);
                        const nc_block_t* block = nc_block_registry_get(
                                block_registry,
                                (nc_block_type_t)chunk[block_index]);
                        nc__chunk_compute_face_data(
                                block,
                                light_levels_and_neighbors,
                                columns->opaque,
                                direction,
                                block_coords.x,
                                block_coords.y,
                                block_coords.z,
                                nc_mesh_face_data_vec_grow(face_data_result, 1));
                    }
                }
            }
        }
    }
}

// Whether a full block emits no face towards the adjacent block. It must agree with the face culling in
// nc__chunk_compute_mesh: opaque blocks are only covered by other opaque ones, transparent blocks by any full block.
static bool nc__chunk_face_is_hidden(
    const nc_block_registry_t* block_registry,
    const uint16_t block_type,
    const uint16_t adjacent_block_type
) {
    const nc_block_t* block = nc_block_registry_get(block_registry, (nc_block_type_t)block_type);
    return nc__chunk_block_is_full_for_pass(block_registry, adjacent_block_type, false)
            || ((block->flags & NC_BLOCK_FLAG_TRANSPARENT) != 0
                    && nc__chunk_block_is_full_for_pass(block_registry, adjacent_block_type, true));
}

// Most chunks are nothing but air, water, or stone, buried among more of the same. Their meshes are empty, and finding
// that out by looking at the six touching layers is much cheaper than meshing them. Unloaded neighbors hide the chunk
// too, because faces against the void never exist. False negatives are fine.
static bool nc__chunk_is_hidden(
    const nc_block_registry_t* block_registry,
    const nc_chunk_t* chunk,
    const uint16_t* chunk_and_neighbors[3][3][3]
) {
    if (!nc_chunk_is_uniform(chunk)) {
        return false;
    }
    const uint16_t block_type = chunk->blocks[0];
    const nc_block_model_t* model = nc_block_registry_get_model(block_registry, (nc_block_type_t)block_type);
    if (!(model->flags & NC_BLOCK_MODEL_FLAGS_FULL_BIT)) {
        return !model->quads.count;
    }

    // The layers tend to be uniform too, so only look at a block type when it changes.
    int last_covering_type = -1;
    for (int direction = 0; direction < 6; direction++) {
        const int8_t* offset = nc__chunk_direction_offsets[direction];
        const uint16_t* neighbor = nc__chunk_get_facing_neighbor(chunk_and_neighbors, direction);
        if (!neighbor) {
            continue;
        }
        for (int a = 0; a < NC_CHUNK_SIZE; a++) {
            for (int b = 0; b < NC_CHUNK_SIZE; b++) {
                // The neighbor's layer that touches this chunk is at the opposite end of the axis.
                const int x = offset[0] ? (offset[0] < 0 ? NC_CHUNK_SIZE - 1 : 0) : a;
                const int y = offset[1] ? (offset[1] < 0 ? NC_CHUNK_SIZE - 1 : 0) : offset[0] ? a : b;
                const int z = offset[2] ? (offset[2] < 0 ? NC_CHUNK_SIZE - 1 : 0) : b;
                const uint16_t adjacent_block_type = neighbor[NC_CHUNK_COORDS_TO_INDEX(x, y, z)];
                if (adjacent_block_type == last_covering_type) {
                    continue;
                }
                if (!nc__chunk_face_is_hidden(block_registry, block_type, adjacent_block_type)) {
                    return false;
                }
                last_covering_type = adjacent_block_type;
            }
        }
    }
    return true;
}

// A face samples occlusion and light from the 3x3 blocks in front of it, and nothing else in the mesh looks outside the
// chunk. So a neighbor only matters if some block touching it has a visible face whose samples reach into it.
bool nc_mesher_chunk_depends_on_neighbor(
    const nc_block_registry_t* block_registry,
    const uint16_t* chunk_and_neighbors[3][3][3],
    const vkm_bvec3 neighbor_offset
) {
    const int neighbor_coords[3] = { neighbor_offset.x, neighbor_offset.y, neighbor_offset.z };
    const bool shares_face = (neighbor_offset.x != 0) + (neighbor_offset.y != 0) + (neighbor_offset.z != 0) == 1;
    // Only a layer, a row, or a corner of this chunk touches the neighbor.
    int min[3];
    int max[3];
    for (int axis = 0; axis < 3; axis++) {
        min[axis] = neighbor_coords[axis] > 0 ? NC_CHUNK_SIZE - 1 : 0;
        max[axis] = neighbor_coords[axis] < 0 ? 0 : NC_CHUNK_SIZE - 1;
    }

    const uint16_t* chunk = chunk_and_neighbors[1][1][1];
    for (int z = min[2]; z <= max[2]; z++) {
        for (int y = min[1]; y <= max[1]; y++) {
            for (int x = min[0]; x <= max[0]; x++) {
                const uint16_t block_type = chunk[NC_CHUNK_COORDS_TO_INDEX(x, y, z)];
                const nc_block_model_t* model = nc_block_registry_get_model(
                        block_registry,
                        (nc_block_type_t)block_type);
                if (!(model->flags & NC_BLOCK_MODEL_FLAGS_FULL_BIT)) {
                    if (model->quads.count) {
                        return true; // Never culled, so its samples always count.
                    }
                    continue;
                }
                if (shares_face) {
                    return true; // The neighbor itself decides whether the face between them is visible.
                }

                for (int direction = 0; direction < 6; direction++) {
                    const int8_t* offset = nc__chunk_direction_offsets[direction];
                    const int adjacent[3] = { x + offset[0], y + offset[1], z + offset[2] };
                    // The samples spread sideways, but stay on the plane right in front of the face.
                    const int axis = direction < 2 ? 1 : direction < 4 ? 0 : 2;
                    if (nc_block_coord_to_chunk_coord(adjacent[axis]) != neighbor_coords[axis]) {
                        continue;
                    }
                    // This face looks out of the chunk. If there's only void there, then the face doesn't exist, and
                    // the arrival of the chunk that it looks at will force a rebuild anyway.
                    if (neighbor_coords[axis] && !nc__chunk_get_facing_neighbor(chunk_and_neighbors, direction)) {
                        continue;
                    }
                    const uint16_t adjacent_block_type = nc__chunk_get_block(
                            chunk_and_neighbors,
                            adjacent[0],
                            adjacent[1],
                            adjacent[2]);
                    if (!nc__chunk_face_is_hidden(block_registry, block_type, adjacent_block_type)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool nc_mesher_upload_chunk(
    const nc_block_registry_t* block_registry,
    nc_renderer_t* renderer,
    nc_chunk_t* chunk,
    const uint16_t* chunk_and_neighbors[3][3][3],
    const uint8_t* light_levels_and_neighbors[3][3][3]
) {
    if (nc__chunk_is_hidden(block_registry, chunk, chunk_and_neighbors)) {
        nc_renderer_destroy_chunk_mesh(renderer, chunk->mesh);
        chunk->mesh = NULL;
        chunk->opaque_quad_count = 0;
        chunk->transparent_quad_count = 0;
        return true;
    }

    nc_mesh_quad_vec opaque_quads;
    nc_mesh_quad_vec transparent_quads;
    nc_mesh_face_data_vec opaque_face_data;
    nc_mesh_face_data_vec transparent_face_data;
    nc__chunk_columns_t columns;
    nc__chunk_build_columns(block_registry, chunk_and_neighbors, &columns);
    nc__chunk_compute_mesh(
            block_registry,
            chunk_and_neighbors,
            light_levels_and_neighbors,
            &columns,
            &opaque_quads,
            &opaque_face_data,
            false);
    nc__chunk_compute_mesh(
            block_registry,
            chunk_and_neighbors,
            light_levels_and_neighbors,
            &columns,
            &transparent_quads,
            &transparent_face_data,
            true);

    const nc_renderer_chunk_mesh_data_t opaque = {
        .quads = opaque_quads.array,
        .face_data = opaque_face_data.array,
        .quad_count = opaque_quads.count,
        .face_data_count = opaque_face_data.count,
    };
    const nc_renderer_chunk_mesh_data_t transparent = {
        .quads = transparent_quads.array,
        .face_data = transparent_face_data.array,
        .quad_count = transparent_quads.count,
        .face_data_count = transparent_face_data.count,
    };
    const bool result = nc_renderer_upload_chunk_mesh(renderer, &chunk->mesh, &opaque, &transparent);
    if (result) {
        chunk->opaque_quad_count = opaque_quads.count;
        chunk->transparent_quad_count = transparent_quads.count;
    }

    nc_mesh_face_data_vec_fini(&opaque_face_data);
    nc_mesh_quad_vec_fini(&opaque_quads);
    nc_mesh_face_data_vec_fini(&transparent_face_data);
    nc_mesh_quad_vec_fini(&transparent_quads);
    return result;
}

bool nc_mesher_export_obj(const char* filename, const nc_mesh_quad_vec* quads) {
    FILE* file = fopen(filename, "w");
    if (!file) {
        return false;
    }

    // Write vertices to the file.
    for (uint32_t i = 0; i < quads->count; i++) {
        static const float colors[4][3] = {
            { 0.0f, 0.0f, 0.0f },
            { 1.0f, 0.0f, 0.0f },
            { 1.0f, 1.0f, 0.0f },
            { 0.0f, 1.0f, 0.0f },
        };

        const nc_mesh_quad_t quad = ((const nc_mesh_quad_t*)quads->array)[i];

        vkm_ubvec3 position = nc__world_to_sample_coords(quad.direction, quad.plane, quad.quad.x, quad.quad.y);
        (void)fprintf(file, "v %u %u %u %f %f %f\n", position.x, position.y, position.z,
                colors[0][0], colors[0][1], colors[0][2]);

        position = nc__world_to_sample_coords(
                quad.direction,
                quad.plane,
                quad.quad.x + quad.quad.width,
                quad.quad.y);
        (void)fprintf(file, "v %u %u %u %f %f %f\n", position.x, position.y, position.z,
                colors[1][0], colors[1][1], colors[1][2]);

        position = nc__world_to_sample_coords(
                quad.direction,
                quad.plane,
                quad.quad.x + quad.quad.width,
                quad.quad.y + quad.quad.height);
        (void)fprintf(file, "v %u %u %u %f %f %f\n", position.x, position.y, position.z,
                colors[2][0], colors[2][1], colors[2][2]);

        position = nc__world_to_sample_coords(
                quad.direction,
                quad.plane,
                quad.quad.x,
                quad.quad.y + quad.quad.height);
        (void)fprintf(file, "v %u %u %u %f %f %f\n", position.x, position.y, position.z,
                colors[3][0], colors[3][1], colors[3][2]);
    }

    // Write faces to the file.
    // Note: OBJ file indices start at 1. The vertex list is always A, B, C, D, but the local quad basis is
    // left-handed for directions 0, 2 and 5, so the other directions need the reversed face order for outward normals.
    for (uint32_t i = 0; i < (uint32_t)quads->count; i++) {
        const nc_mesh_quad_t quad = ((const nc_mesh_quad_t*)quads->array)[i];
        if (quad.direction == 0 || quad.direction == 2 || quad.direction == 5) {
            (void)fprintf(file, "f %u %u %u %u\n", i * 4 + 1, i * 4 + 2, i * 4 + 3, i * 4 + 4);
        } else {
            (void)fprintf(file, "f %u %u %u %u\n", i * 4 + 1, i * 4 + 4, i * 4 + 3, i * 4 + 2);
        }
    }

    return fclose(file) == 0;
}
