#include "trace_scene.hpp"

namespace
{
SurfaceMaterial describe(Block b)
{
    SurfaceMaterial m{b.material, b.shape,   b.flags, b.facing * 2 + (b.id & 1), 0, 0, 1.5f,
                      0,          {1, 1, 1}, 0,       {.04f, .025f, .015f},      1};
    switch (b.material)
    {
    case 60:  // Steel ladder
    case 61:  // Iron bars
    case 63:  // Iron door top
    case 64:  // Iron door bottom
    case 65:  // Iron fence
    case 66:  // Iron meshed fence
    case 67:  // Metal fence
    case 68:  // Prison bars
    case 87:  // Chain
    case 177: // Manhole cover
    case 178: // Sewer grate
    case 187: // Ventilation grate
    case 316: // Damaged steel ladder
    case 336: // Rail Z
    case 338: // Rail X
        m.metal = 1;
        break;
    case 273: // Copper pipe
    case 276: // Steel pipe
    case 279: // Iron pipe
    case 392: // Steel shutters upper
    case 393: // Steel shutters lower
    case 394: // Iron shutters upper
    case 395: // Iron shutters lower
        m.metal = 1;
        break;
    case 294: // Smooth copper pipe
    case 297: // Smooth steel pipe
    case 300: // Smooth iron pipe
        m.metal = 1;
        break;
    case 41:
    case 264:
    case 265:
        m.transmission = 1;
        m.ior = 1.52f;
        break;
    case 138: // Ice 
        m.transmission = .94f;
        m.ior = 1.31f;
        m.absorption[0] = .18f;
        m.absorption[1] = .055f;
        m.absorption[2] = .022f;
        break;
    case 71: // Oxidized sheet metal
        m.metal = .55f;
        break;
    case 72:
    case 117:
    case 118:
    case 119:
    case 172:
    case 194:
    case 204:
    case 205:
    case 217:
    case 62:
    case 137:
        m.metal = 1;
        break;
    case 135:
    case 86:
    case 89:
    case 90:
    case 91:
        m.strength = 9;
        break;
    }
    return m;
}
} 
void TraceScene::pack(int key, const Chunk &chunk)
{
    uint32_t mask[2]{};
    std::array<uint32_t, pageWords> words{};
    for (unsigned i = 0; i < chunk.size(); ++i)
    {
        unsigned index = chunk[i];
        if (!index || materials[index].tile == 1)
            continue; 
        unsigned x = i >> 8, y = (i >> 4) & 15, z = i & 15;
        unsigned bit = (x >> 2) * 16 + (y >> 2) * 4 + (z >> 2);
        mask[bit >> 5] |= 1u << (bit & 31);
        words[i >> 1] |= index << ((i & 1) * 16);
        if (materials[index].strength > 0)
        {
            unsigned wx = (key >> 8) * 16 + x, wy = ((key >> 4) & 15) * 16 + y, wz = (key & 15) * 16 + z;
            lights.push_back((wx << 16) | (wy << 8) | wz);
        }
    }
    if (mask[0] || mask[1])
    {
        grid[key * 3] = uint32_t((grid.size() - directoryWords) / pageWords + 1);
        grid[key * 3 + 1] = mask[0];
        grid[key * 3 + 2] = mask[1];
        grid.insert(grid.end(), words.begin(), words.end());
    }
}

void TraceScene::load(std::shared_ptr<World> next)
{
    world = std::move(next);
    materials.clear();
    materials.reserve(world->palette.size());
    for (auto block : world->palette)
        materials.push_back(describe(block));

    lights.clear();
    grid.assign(directoryWords, 0);
    for (int key = 0; key < int(world->chunks.size()); ++key)
        if (const auto &chunk = world->chunks[key])
            pack(key, *chunk);
}
