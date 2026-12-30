#include <stdint.h>

#include <novacube/macros.h>
NC_IGNORE_ALL_WARNINGS_BEGIN
#include <FastNoiseLite.h>
NC_IGNORE_ALL_WARNINGS_END

#include <novacube/block.h>
#include <novacube/cvkm.h>
#include <novacube/terrain_generation.h>

void nc_terrain_generator_generate_chunk(
    const nc_terrain_generator_t* generator,
    const vkm_ivec3* chunk_coords,
    uint16_t blocks[NC_BLOCKS_PER_CHUNK]
) {
    const int base_y = nc_chunk_local_coord_to_block_coord(chunk_coords->y, 0);
    for (int z = 0, index = 0; z < NC_CHUNK_SIZE; z++) {
        const int block_z = nc_chunk_local_coord_to_block_coord(chunk_coords->z, z);
        // Each X/Z column has one elevation. Keep the writes contiguous along X.
        int elevations[NC_CHUNK_SIZE];
        for (int x = 0; x < NC_CHUNK_SIZE; x++) {
            const int block_x = nc_chunk_local_coord_to_block_coord(chunk_coords->x, x);
            float sample = fnlGetNoise2D(
                    &generator->noise_state,
                    (FNLfloat)block_x + 0.5,
                    (FNLfloat)block_z + 0.5);
            const float height = vkm_pow(sample, 2.0f) * 40.0f;
            sample = sample < 0.0f ? -height : height;
            // Chunk Y ranges meet at zero, so the whole chunk uses the same scale.
            if (base_y < 0) {
                sample *= 0.4f;
            }
            elevations[x] = (int)sample;
        }

        for (int y = 0; y < NC_CHUNK_SIZE; y++) {
            const int block_y = base_y + y;
            const nc_block_type_t above = block_y <= 0 ? NC_BLOCK_TYPE_WATER : NC_BLOCK_TYPE_AIR;
            const nc_block_type_t surface = block_y <= 0 ? NC_BLOCK_TYPE_SAND : NC_BLOCK_TYPE_GRASS;
            const nc_block_type_t shallow = block_y <= 0 ? NC_BLOCK_TYPE_SAND : NC_BLOCK_TYPE_DIRT;

            for (int x = 0; x < NC_CHUNK_SIZE; x++, index++) {
                const int depth = elevations[x] - block_y;
                // Below the surface, two shallow layers cover the stone.
                blocks[index] = depth < 0 ? above : depth == 0 ? surface : depth <= 2 ? shallow : NC_BLOCK_TYPE_STONE;
            }
        }
    }
}
