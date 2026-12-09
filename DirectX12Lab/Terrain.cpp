#include "Terrain.h"
#include "GBuffer.h"
#include "stb_image.h"          // реализация (STB_IMAGE_IMPLEMENTATION) лежит в RenderingSystem2.cpp
#include <d3dcompiler.h>
#include <stdexcept>
#include <cstdio>
#include <cstring>
#include <cfloat>
#include <cmath>
#include <algorithm>

using namespace DirectX;
using Microsoft::WRL::ComPtr;

namespace
{
    void Check(HRESULT hr, const char* what)
    {
        if (FAILED(hr))
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "Terrain: %s (hr=0x%08X)", what, (unsigned)hr);
            OutputDebugStringA(buf); OutputDebugStringA("\n");
            throw std::runtime_error(buf);
        }
    }

    bool IsPow2(uint32_t v) { return v != 0 && (v & (v - 1)) == 0; }
    int  Log2U(uint32_t v)  { int r = 0; while (v >>= 1) ++r; return r; }

    D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE t)
    {
        D3D12_HEAP_PROPERTIES p{};
        p.Type = t; p.CreationNodeMask = 1; p.VisibleNodeMask = 1;
        return p;
    }

    D3D12_RESOURCE_DESC BufferDesc(UINT64 bytes)
    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes; d.Height = 1; d.DepthOrArraySize = 1;
        d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return d;
    }

    // Один узел квадродерева на GPU — читается вершинным шейдером по SV_InstanceID.
    struct NodeGpu
    {
        float    originX, originZ;   // мировой XZ угла узла
        float    size;               // мировая сторона узла
        uint32_t level;              // уровень LOD == номер mip-а карты высот
        uint32_t texX, texY;         // первый отсчёт узла в mip-е `level`
        float    skirt;              // глубина шторки (мировые единицы)
        float    pad;
    };
    static_assert(sizeof(NodeGpu) == 32, "NodeGpu должен быть 32 байта (см. Terrain.hlsl)");

    struct alignas(16) TerrainCB
    {
        XMFLOAT4X4 ViewProj;                 // транспонированная (как и остальные CB проекта)
        XMFLOAT3   EyePos;   float HeightScale;
        uint32_t   Cells, NodeQuads, DebugLod, HasColor;
        XMFLOAT2   Origin;   float WorldSize, pad;
    };
    static_assert(sizeof(TerrainCB) == 112, "TerrainCB layout (см. Terrain.hlsl)");

    constexpr int      kCbSlots  = 8;        // 0 = камера, 1..4 = каскады теней
    constexpr uint32_t kCbStride = 256;

    // Расстояние от точки до AABB (0, если точка внутри).
    float DistToBox(const BoundingBox& b, const XMFLOAT3& p)
    {
        float dx = (std::max)((std::max)(b.Center.x - b.Extents.x - p.x, 0.f), p.x - (b.Center.x + b.Extents.x));
        float dy = (std::max)((std::max)(b.Center.y - b.Extents.y - p.y, 0.f), p.y - (b.Center.y + b.Extents.y));
        float dz = (std::max)((std::max)(b.Center.z - b.Extents.z - p.z, 0.f), p.z - (b.Center.z + b.Extents.z));
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
Terrain::~Terrain()
{
    if (m_nodeBuf && m_nodeMapped) m_nodeBuf->Unmap(0, nullptr);
    if (m_cb && m_cbMapped)        m_cb->Unmap(0, nullptr);
}

// ─────────────────────────────────────────────────────────────────────────────
bool Terrain::Init(ID3D12Device* device, ID3D12CommandQueue* queue,
                   ID3D12CommandAllocator* alloc, ID3D12GraphicsCommandList* cmd,
                   ID3D12DescriptorHeap* srvHeap, uint32_t srvDescSize, uint32_t srvFirstSlot)
{
    m_device      = device;
    m_heap        = srvHeap;
    m_srvDescSize = srvDescSize;

    D3D12_GPU_DESCRIPTOR_HANDLE g = srvHeap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += (UINT64)srvFirstSlot * srvDescSize;
    m_srvGpu = g;

    LoadHeights();
    LoadColormap();

    // Квадродерево над блоками kNodeQuads x kNodeQuads клеток
    const uint32_t leaves = m_cells / kNodeQuads;
    m_maxLevel = Log2U(leaves);
    if (m_maxLevel > 7)
        throw std::runtime_error("Terrain: карта слишком большая (максимум 128x128 листьев, т.е. 8192 клетки)");

    m_nodes.clear();
    m_nodes.reserve((size_t)leaves * leaves * 4 / 3 + 8);
    m_root = BuildNode(m_maxLevel, 0, 0);

    UploadResources(queue, alloc, cmd);

    // ── SRV: t0 = карта высот, t1 = список узлов, t2 = цветовая карта ────
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = srvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)srvFirstSlot * srvDescSize;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                  = DXGI_FORMAT_R16_UNORM;     // данные, не цвет: БЕЗ sRGB
        sd.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2DArray.MostDetailedMip = 0;
        sd.Texture2DArray.MipLevels       = 1;
        sd.Texture2DArray.FirstArraySlice = 0;
        sd.Texture2DArray.ArraySize       = (UINT)m_maxLevel + 1;
        m_device->CreateShaderResourceView(m_heightTex.Get(), &sd, cpu);
    }
    cpu.ptr += srvDescSize;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                  = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension           = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.FirstElement     = 0;
        sd.Buffer.NumElements      = m_nodeCapacity;
        sd.Buffer.StructureByteStride = sizeof(NodeGpu);
        m_device->CreateShaderResourceView(m_nodeBuf.Get(), &sd, cpu);
    }
    cpu.ptr += srvDescSize;
    {
        // Если цветовой карты нет — создаём «пустой» дескриптор (читать его шейдер не будет: HasColor = 0)
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels     = 1;
        m_device->CreateShaderResourceView(m_hasColor ? m_colorTex.Get() : nullptr, &sd, cpu);
    }

    BuildPipeline();
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// LoadHeights — собираем общий массив высот.
//
// Источники (по порядку): тайлы tile_<x>_<y>.png, затем один heightmap.png.
// Размер карты S по стороне:
//   * S = 2^k + 1 (1025, 2049, ...) — как экспортирует World Machine: самый
//     правый столбец и самая нижняя строка — РЕАЛЬНЫЕ отсчёты, соседние узлы
//     делят общий край. Клеток 2^k.
//   * S = 2^k — последняя строка/столбец достраиваются повтором края.
// Строка изображения переворачивается, чтобы верх картинки был «севером» (+Z) —
// тогда вид сверху совпадает с превью карты и с цветовой картой.
// ─────────────────────────────────────────────────────────────────────────────
void Terrain::LoadHeights()
{
    auto tilePath = [&](int x, int y)
    {
        char b[512];
        std::snprintf(b, sizeof(b), "%s/tile_%d_%d.png", m_cfg.dir.c_str(), x, y);
        return std::string(b);
    };

    int w = 0, h = 0, c = 0;
    uint32_t S = 0;
    std::vector<uint16_t> raw;                 // S*S, строка 0 = минимальный Z

    if (stbi_info(tilePath(0, 0).c_str(), &w, &h, &c))
    {
        const int T = w;
        if (w != h)
            throw std::runtime_error("Terrain: тайл карты высот должен быть квадратным");

        int tilesX = 0, tilesY = 0;
        while (stbi_info(tilePath(tilesX, 0).c_str(), &w, &h, &c)) ++tilesX;
        while (stbi_info(tilePath(0, tilesY).c_str(), &w, &h, &c)) ++tilesY;
        if (tilesX != tilesY)
            throw std::runtime_error("Terrain: сетка тайлов должна быть квадратной, найдено " +
                                     std::to_string(tilesX) + " x " + std::to_string(tilesY));

        S = (uint32_t)tilesX * (uint32_t)T;
        raw.assign((size_t)S * S, 0);
        for (int ty = 0; ty < tilesY; ++ty)
        {
            for (int tx = 0; tx < tilesX; ++tx)
            {
                const std::string p = tilePath(tx, ty);
                stbi_us* px = stbi_load_16(p.c_str(), &w, &h, &c, 1);   // 8-бит тоже растянется до 16
                if (!px || w != T || h != T)
                {
                    if (px) stbi_image_free(px);
                    throw std::runtime_error("Terrain: не удалось прочитать тайл (или другой размер): " + p);
                }
                for (int r = 0; r < T; ++r)
                {
                    const size_t gz = (size_t)(S - 1) - ((size_t)ty * T + r);
                    std::memcpy(&raw[gz * S + (size_t)tx * T],
                                px + (size_t)r * T, (size_t)T * sizeof(uint16_t));
                }
                stbi_image_free(px);
            }
        }
    }
    else
    {
        const std::string p = m_cfg.dir + "/heightmap.png";
        if (!stbi_info(p.c_str(), &w, &h, &c))
        {
            char cwd[MAX_PATH] = {};
            GetCurrentDirectoryA(MAX_PATH, cwd);
            throw std::runtime_error(
                "Terrain: не найдена карта высот.\nОжидается файл '" + p + "' (16-bit grayscale PNG)\n"
                "или тайлы '" + m_cfg.dir + "/tile_<x>_<y>.png'.\nТекущий каталог программы: " + cwd);
        }
        if (w != h)
            throw std::runtime_error("Terrain: heightmap.png должна быть квадратной, а она " +
                                     std::to_string(w) + " x " + std::to_string(h));
        S = (uint32_t)w;
        stbi_us* px = stbi_load_16(p.c_str(), &w, &h, &c, 1);
        if (!px) throw std::runtime_error("Terrain: не удалось прочитать " + p);
        raw.assign((size_t)S * S, 0);
        for (uint32_t r = 0; r < S; ++r)
            std::memcpy(&raw[(size_t)(S - 1 - r) * S], px + (size_t)r * S, (size_t)S * sizeof(uint16_t));
        stbi_image_free(px);
    }

    // ── размер: 2^k + 1 (общий край) или 2^k (достроим край) ────────────
    if (S >= 2 && IsPow2(S - 1) && S - 1 >= kNodeQuads)
    {
        m_cells   = S - 1;
        m_texSize = S;
        m_heights = std::move(raw);
    }
    else if (IsPow2(S) && S >= kNodeQuads)
    {
        m_cells   = S;
        m_texSize = S + 1;
        m_heights.assign((size_t)m_texSize * m_texSize, 0);
        for (uint32_t z = 0; z < m_texSize; ++z)
        {
            const uint32_t zz = (std::min)(z, S - 1);
            for (uint32_t x = 0; x < m_texSize; ++x)
                m_heights[(size_t)z * m_texSize + x] = raw[(size_t)zz * S + (std::min)(x, S - 1)];
        }
    }
    else
    {
        throw std::runtime_error(
            "Terrain: размер карты " + std::to_string(S) + " не подходит. Нужно 2^k или 2^k+1 "
            "(например 1024, 1025, 2048, 2049), минимум " + std::to_string(kNodeQuads) + ".");
    }

    // ── нормализация: растягиваем реальный диапазон высот на 0..65535 ────
    // (World Machine часто использует лишь часть диапазона — рельеф вышел бы
    // плоским; после растяжки heightScale = высота рельефа в мировых единицах)
    if (m_cfg.normalizeHeights)
    {
        uint16_t lo = 0xFFFF, hi = 0;
        for (uint16_t v : m_heights) { lo = (std::min)(lo, v); hi = (std::max)(hi, v); }
        if (hi > lo)
        {
            const float k = 65535.0f / (float)(hi - lo);
            for (uint16_t& v : m_heights)
                v = (uint16_t)((float)(v - lo) * k + 0.5f);
        }
    }

    m_worldSize = m_cfg.worldSize;
    m_spacing   = m_worldSize / (float)m_cells;
    m_origin    = { -0.5f * m_worldSize, -0.5f * m_worldSize };
}

// ─────────────────────────────────────────────────────────────────────────────
// LoadColormap — необязательная цветовая карта terrain/colormap.png.
// Накладывается на весь ландшафт по мировым XZ (одна текстура на всю карту).
// Читается как обычные 8-бит данные RGBA (как и остальные текстуры проекта).
// ─────────────────────────────────────────────────────────────────────────────
void Terrain::LoadColormap()
{
    m_hasColor = false;
    const std::string p = m_cfg.dir + "/colormap.png";
    int w = 0, h = 0, c = 0;
    if (!stbi_info(p.c_str(), &w, &h, &c)) return;
    if (w > 16384 || h > 16384) return;

    stbi_uc* px = stbi_load(p.c_str(), &w, &h, &c, 4);
    if (!px) return;
    m_colorW = (uint32_t)w;
    m_colorH = (uint32_t)h;
    m_colorPixels.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    m_hasColor = true;
}

// ─────────────────────────────────────────────────────────────────────────────
// BuildNode — рекурсивно строим квадродерево. Возвращает индекс узла.
// Узел уровня L покрывает (2^L)^2 листьев, т.е. kNodeQuads*2^L клеток карты.
// AABB считаем по ПОЛНОМУ разрешению (для листа — 129x129 отсчётов с общей
// границей) и опускаем вниз на глубину шторки: AABB заведомо накрывает и
// прореженную поверхность грубых LOD, и сами шторки.
// ─────────────────────────────────────────────────────────────────────────────
int Terrain::BuildNode(int level, int ix, int iy)
{
    Node n;
    n.level = level; n.ix = ix; n.iy = iy;
    n.size  = (float)kNodeQuads * m_spacing * (float)(1 << level);
    n.originX = m_origin.x + ix * n.size;
    n.originZ = m_origin.y + iy * n.size;
    n.skirt = n.size / (float)kNodeQuads * m_cfg.skirtSamples;

    uint16_t lo = 0xFFFF, hi = 0;
    if (level == 0)
    {
        const uint32_t x0 = (uint32_t)ix * kNodeQuads, z0 = (uint32_t)iy * kNodeQuads;
        const uint32_t x1 = (std::min)(x0 + kNodeQuads, m_texSize - 1);
        const uint32_t z1 = (std::min)(z0 + kNodeQuads, m_texSize - 1);
        for (uint32_t z = z0; z <= z1; ++z)
        {
            const uint16_t* row = &m_heights[(size_t)z * m_texSize];
            for (uint32_t x = x0; x <= x1; ++x)
            {
                lo = (std::min)(lo, row[x]);
                hi = (std::max)(hi, row[x]);
            }
        }
    }
    else
    {
        // дети: порядок child[dz*2 + dx]
        for (int dz = 0; dz < 2; ++dz)
            for (int dx = 0; dx < 2; ++dx)
                n.child[dz * 2 + dx] = BuildNode(level - 1, ix * 2 + dx, iy * 2 + dz);

        // min/max родителя = min/max детей (восстанавливаем из их AABB)
        float cmin = FLT_MAX, cmax = -FLT_MAX;
        for (int k = 0; k < 4; ++k)
        {
            const Node& ch = m_nodes[n.child[k]];
            cmin = (std::min)(cmin, ch.box.Center.y - ch.box.Extents.y + ch.skirt);
            cmax = (std::max)(cmax, ch.box.Center.y + ch.box.Extents.y);
        }
        const float minY = cmin;                                  // без шторки
        const float maxY = cmax;
        const float bot  = minY - n.skirt;
        n.box = BoundingBox(XMFLOAT3(n.originX + 0.5f * n.size, 0.5f * (bot + maxY), n.originZ + 0.5f * n.size),
                            XMFLOAT3(0.5f * n.size, 0.5f * (maxY - bot), 0.5f * n.size));
        m_nodes.push_back(n);
        return (int)m_nodes.size() - 1;
    }

    const float minY = (float)lo / 65535.f * m_cfg.heightScale;
    const float maxY = (float)hi / 65535.f * m_cfg.heightScale;
    const float bot  = minY - n.skirt;
    n.box = BoundingBox(XMFLOAT3(n.originX + 0.5f * n.size, 0.5f * (bot + maxY), n.originZ + 0.5f * n.size),
                        XMFLOAT3(0.5f * n.size, 0.5f * (maxY - bot), 0.5f * n.size));
    m_nodes.push_back(n);
    return (int)m_nodes.size() - 1;
}

// ─────────────────────────────────────────────────────────────────────────────
// UploadResources — карта высот (Texture2DArray: слой = уровень LOD), цветовая
// карта, индексный буфер меша узла, буфер списка узлов и константы.
// Всё заливается одним списком команд.
// ─────────────────────────────────────────────────────────────────────────────
void Terrain::UploadResources(ID3D12CommandQueue* q, ID3D12CommandAllocator* a,
                              ID3D12GraphicsCommandList* c)
{
    const UINT levels = (UINT)m_maxLevel + 1;
    auto defHeap = Heap(D3D12_HEAP_TYPE_DEFAULT);
    auto upHeap  = Heap(D3D12_HEAP_TYPE_UPLOAD);

    // ── карта высот: Texture2DArray R16_UNORM, слой L = каждый 2^L-й отсчёт ──
    // Слой L использует левый верхний угол ((cells>>L)+1)^2 отсчётов; остальное
    // не читается (шейдер зажимает координаты). Все слои одного размера — так
    // проще, чем mip-цепочка, у которой размеры уровней округляются вниз
    // (для 1025 это дало бы 512 вместо нужных 513 отсчётов).
    D3D12_RESOURCE_DESC td{};
    td.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width            = m_texSize;
    td.Height           = m_texSize;
    td.DepthOrArraySize = (UINT16)levels;
    td.MipLevels        = 1;
    td.Format           = DXGI_FORMAT_R16_UNORM;
    td.SampleDesc.Count = 1;
    td.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    Check(m_device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &td,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_heightTex)), "create heightmap");

    // MipLevels == 1  =>  номер подресурса == номер слоя массива
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(levels);
    std::vector<UINT>   rows(levels);
    std::vector<UINT64> rowBytes(levels);
    UINT64 totalBytes = 0;
    m_device->GetCopyableFootprints(&td, 0, levels, 0, fp.data(), rows.data(), rowBytes.data(), &totalBytes);

    ComPtr<ID3D12Resource> texUpload;
    {
        auto bd = BufferDesc(totalBytes);
        Check(m_device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&texUpload)), "create heightmap upload");
        uint8_t* base = nullptr;
        D3D12_RANGE rr{ 0, 0 };
        Check(texUpload->Map(0, &rr, reinterpret_cast<void**>(&base)), "map heightmap upload");
        std::memset(base, 0, (size_t)totalBytes);
        for (UINT L = 0; L < levels; ++L)
        {
            const uint32_t lim = m_cells >> L;                  // последний индекс отсчёта на уровне L
            for (uint32_t r = 0; r <= lim; ++r)
            {
                uint16_t* dst = reinterpret_cast<uint16_t*>(
                    base + fp[L].Offset + (size_t)r * fp[L].Footprint.RowPitch);
                const uint16_t* srcRow = &m_heights[((size_t)r << L) * m_texSize];
                for (uint32_t x = 0; x <= lim; ++x)
                    dst[x] = srcRow[(size_t)x << L];
            }
        }
        texUpload->Unmap(0, nullptr);
    }

    // ── цветовая карта (необязательно) ─────────────────────────────────────
    ComPtr<ID3D12Resource> colorUpload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT cfp{};
    if (m_hasColor)
    {
        D3D12_RESOURCE_DESC cd{};
        cd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        cd.Width            = m_colorW;
        cd.Height           = m_colorH;
        cd.DepthOrArraySize = 1;
        cd.MipLevels        = 1;
        cd.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;       // без sRGB — как остальные текстуры проекта
        cd.SampleDesc.Count = 1;
        cd.Layout           = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        Check(m_device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &cd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_colorTex)), "create colormap");

        UINT crows = 0; UINT64 crowBytes = 0, ctotal = 0;
        m_device->GetCopyableFootprints(&cd, 0, 1, 0, &cfp, &crows, &crowBytes, &ctotal);

        auto bd = BufferDesc(ctotal);
        Check(m_device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&colorUpload)), "create colormap upload");
        uint8_t* base = nullptr;
        D3D12_RANGE rr{ 0, 0 };
        Check(colorUpload->Map(0, &rr, reinterpret_cast<void**>(&base)), "map colormap upload");
        for (uint32_t y = 0; y < m_colorH; ++y)
            std::memcpy(base + cfp.Offset + (size_t)y * cfp.Footprint.RowPitch,
                        &m_colorPixels[(size_t)y * m_colorW * 4], (size_t)m_colorW * 4);
        colorUpload->Unmap(0, nullptr);
    }

    // ── индексный буфер: сетка (G+3)^2 вершин, внешнее кольцо = шторки ─────
    // Вершины не хранятся вообще: VS по SV_VertexID восстанавливает (x, z).
    // Порядок обхода: лицевая сторона (вид сверху) — по часовой стрелке.
    const uint32_t V = kNodeQuads + 3;
    std::vector<uint16_t> indices;
    indices.reserve((size_t)(V - 1) * (V - 1) * 6);
    for (uint32_t j = 0; j + 1 < V; ++j)
    {
        for (uint32_t i = 0; i + 1 < V; ++i)
        {
            const uint16_t v00 = (uint16_t)(j * V + i),       v10 = (uint16_t)(j * V + i + 1);
            const uint16_t v01 = (uint16_t)((j + 1) * V + i), v11 = (uint16_t)((j + 1) * V + i + 1);
            indices.push_back(v00); indices.push_back(v01); indices.push_back(v10);
            indices.push_back(v10); indices.push_back(v01); indices.push_back(v11);
        }
    }
    m_indexCount = (uint32_t)indices.size();
    const UINT64 ibBytes = (UINT64)indices.size() * sizeof(uint16_t);

    ComPtr<ID3D12Resource> ibUpload;
    {
        auto bd = BufferDesc(ibBytes);
        Check(m_device->CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_indexBuf)), "create index buffer");
        Check(m_device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ibUpload)), "create index upload");
        void* p = nullptr; D3D12_RANGE rr{ 0, 0 };
        Check(ibUpload->Map(0, &rr, &p), "map index upload");
        std::memcpy(p, indices.data(), (size_t)ibBytes);
        ibUpload->Unmap(0, nullptr);
    }
    m_ibv.BufferLocation = m_indexBuf->GetGPUVirtualAddress();
    m_ibv.SizeInBytes    = (UINT)ibBytes;
    m_ibv.Format         = DXGI_FORMAT_R16_UINT;

    // ── список узлов кадра: ёмкость = число узлов дерева (больше выбрать нельзя) ──
    m_nodeCapacity = (uint32_t)m_nodes.size();
    {
        auto bd = BufferDesc((UINT64)m_nodeCapacity * sizeof(NodeGpu));
        Check(m_device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_nodeBuf)), "create node buffer");
        D3D12_RANGE rr{ 0, 0 };
        Check(m_nodeBuf->Map(0, &rr, reinterpret_cast<void**>(&m_nodeMapped)), "map node buffer");
    }
    {
        auto bd = BufferDesc((UINT64)kCbSlots * kCbStride);
        Check(m_device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_cb)), "create constant buffer");
        D3D12_RANGE rr{ 0, 0 };
        Check(m_cb->Map(0, &rr, reinterpret_cast<void**>(&m_cbMapped)), "map constant buffer");
    }

    // ── запись и выполнение копирований ────────────────────────────────────
    Check(a->Reset(), "alloc reset");
    Check(c->Reset(a, nullptr), "list reset");

    for (UINT L = 0; L < levels; ++L)
    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = m_heightTex.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = L;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = texUpload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp[L];
        c->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (m_hasColor)
    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = m_colorTex.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = colorUpload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = cfp;
        c->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    c->CopyBufferRegion(m_indexBuf.Get(), 0, ibUpload.Get(), 0, ibBytes);

    D3D12_RESOURCE_BARRIER bars[3]{};
    UINT nb = 0;
    bars[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bars[nb].Transition.pResource   = m_heightTex.Get();
    bars[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bars[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bars[nb].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ++nb;
    if (m_hasColor)
    {
        bars[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bars[nb].Transition.pResource   = m_colorTex.Get();
        bars[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bars[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bars[nb].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ++nb;
    }
    bars[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bars[nb].Transition.pResource   = m_indexBuf.Get();
    bars[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bars[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bars[nb].Transition.StateAfter  = D3D12_RESOURCE_STATE_INDEX_BUFFER;
    ++nb;
    c->ResourceBarrier(nb, bars);

    Check(c->Close(), "list close");
    ID3D12CommandList* lists[] = { c };
    q->ExecuteCommandLists(1, lists);

    // ждём завершения собственным забором — временные upload-буферы живут до конца функции
    ComPtr<ID3D12Fence> fence;
    Check(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "create fence");
    HANDLE ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    Check(q->Signal(fence.Get(), 1), "signal");
    if (fence->GetCompletedValue() < 1)
    {
        Check(fence->SetEventOnCompletion(1, ev), "set event");
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);
}

// ─────────────────────────────────────────────────────────────────────────────
void Terrain::BuildPipeline()
{
    UINT flags = 0;
#if defined(_DEBUG)
    flags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
    auto compile = [&](const char* entry, const char* target)
    {
        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = D3DCompileFromFile(L"Terrain.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                        entry, target, flags, 0, &blob, &err);
        if (FAILED(hr))
        {
            if (err) throw std::runtime_error(std::string("Terrain.hlsl: ") + (char*)err->GetBufferPointer());
            Check(hr, "compile Terrain.hlsl (файл должен лежать рядом с остальными .hlsl)");
        }
        return blob;
    };
    ComPtr<ID3DBlob> vs     = compile("VSMain",   "vs_5_0");
    ComPtr<ID3DBlob> ps     = compile("PSMain",   "ps_5_0");
    ComPtr<ID3DBlob> psWire = compile("PSWire",   "ps_5_0");
    ComPtr<ID3DBlob> vsShad = compile("VSShadow", "vs_5_0");

    // ── Root signature: b0 (CBV) + таблица t0,t1 (карта высот, список узлов) ──
    {
        D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0,
                                      D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND };
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType    = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable  = { 1, &range };
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;     // t0,t1 — VS; t2 (цвет) — PS

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ComparisonFunc   = D3D12_COMPARISON_FUNC_ALWAYS;
        samp.MaxLOD           = D3D12_FLOAT32_MAX;
        samp.ShaderRegister   = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2; rsd.pParameters = params;
        rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &samp;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;       // вершинного буфера нет — IA layout не нужен

        ComPtr<ID3DBlob> ser, err;
        HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &ser, &err);
        if (FAILED(hr))
        {
            if (err) throw std::runtime_error((char*)err->GetBufferPointer());
            Check(hr, "serialize root signature");
        }
        Check(m_device->CreateRootSignature(0, ser->GetBufferPointer(), ser->GetBufferSize(),
                                            IID_PPV_ARGS(&m_rootSig)), "create root signature");
    }

    D3D12_RASTERIZER_DESC rast{};
    rast.FillMode        = D3D12_FILL_MODE_SOLID;
    // CULL_NONE: у ландшафта шторки смотрят в разные стороны, а виден он почти
    // всегда сверху — проще и надёжнее не отсекать грани.
    rast.CullMode        = D3D12_CULL_MODE_NONE;
    rast.DepthClipEnable = TRUE;

    D3D12_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable    = TRUE;
    ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;

    D3D12_BLEND_DESC blend{};
    for (int i = 0; i < 3; ++i)
        blend.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    // ── G-Buffer PSO (3 RT, как у остальной геометрии) ────────────────────
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature        = m_rootSig.Get();
        pd.VS                    = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS                    = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pd.BlendState            = blend;
        pd.RasterizerState       = rast;
        pd.DepthStencilState     = ds;
        pd.SampleMask            = UINT_MAX;
        pd.InputLayout           = { nullptr, 0 };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets      = 3;
        pd.RTVFormats[0]         = GBuffer::kFormats[GBuffer::Albedo];
        pd.RTVFormats[1]         = GBuffer::kFormats[GBuffer::Normal];
        pd.RTVFormats[2]         = GBuffer::kFormats[GBuffer::Specular];
        pd.DSVFormat             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        pd.SampleDesc.Count      = 1;
        Check(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_gbufPSO)), "create G-Buffer PSO");

        // ── Wireframe: рисуем прямо в back buffer (1 RT), цвет = цвет LOD ──
        pd.PS = { psWire->GetBufferPointer(), psWire->GetBufferSize() };
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
        pd.RTVFormats[2] = DXGI_FORMAT_UNKNOWN;
        Check(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_wirePSO)), "create wireframe PSO");
    }

    // ── Shadow PSO: только VS, глубина D32_FLOAT (как Shadow.hlsl) ────────
    {
        D3D12_RASTERIZER_DESC sr = rast;
        sr.DepthBias            = 1000;
        sr.SlopeScaledDepthBias = 2.0f;
        sr.DepthBiasClamp       = 0.01f;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature        = m_rootSig.Get();
        pd.VS                    = { vsShad->GetBufferPointer(), vsShad->GetBufferSize() };
        pd.BlendState            = D3D12_BLEND_DESC{};
        pd.RasterizerState       = sr;
        pd.DepthStencilState     = ds;
        pd.SampleMask            = UINT_MAX;
        pd.InputLayout           = { nullptr, 0 };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets      = 0;
        pd.DSVFormat             = DXGI_FORMAT_D32_FLOAT;
        pd.SampleDesc.Count      = 1;
        Check(m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_shadowPSO)), "create shadow PSO");
    }
}

// ─────────────────────────────────────────────────────────────────────────────
void Terrain::AdjustLodFactor(float mul)
{
    m_cfg.lodFactor = (std::min)((std::max)(m_cfg.lodFactor * mul, 0.8f), 16.f);
}

// ─────────────────────────────────────────────────────────────────────────────
void Terrain::GetStartCamera(XMFLOAT3& pos, float& yaw, float& pitch) const
{
    pos   = { 0.f, m_cfg.heightScale * 1.5f, -m_worldSize * 0.55f };
    yaw   = 0.f;       // смотрим вдоль +Z
    pitch = -0.35f;
}

// ─────────────────────────────────────────────────────────────────────────────
D3D12_GPU_VIRTUAL_ADDRESS Terrain::CbAddress(int slot) const
{
    return m_cb->GetGPUVirtualAddress() + (UINT64)slot * kCbStride;
}

void Terrain::WriteCb(int slot, const XMFLOAT4X4& viewProjT)
{
    TerrainCB cb{};
    cb.ViewProj    = viewProjT;
    cb.EyePos      = m_eye;
    cb.HeightScale = m_cfg.heightScale;
    cb.Cells       = m_cells;
    cb.NodeQuads   = kNodeQuads;
    cb.DebugLod    = m_debugLod ? 1u : 0u;
    cb.HasColor    = m_hasColor ? 1u : 0u;
    cb.Origin      = m_origin;
    cb.WorldSize   = m_worldSize;
    std::memcpy(m_cbMapped + (size_t)slot * kCbStride, &cb, sizeof(cb));
}

// ─────────────────────────────────────────────────────────────────────────────
// SelectNode — обход квадродерева.
//   1) узел целиком вне фрустума  -> выбрасываем ВМЕСТЕ с поддеревом;
//   2) узел достаточно далеко (или это лист) -> рисуем его одного;
//   3) иначе рекурсивно обходим 4 детей, а сам узел НЕ рисуем.
// Так на каждом участке карты рисуется ровно один уровень: нет дыр и нет
// родителя поверх его потомков.
// ─────────────────────────────────────────────────────────────────────────────
void Terrain::SelectNode(int idx)
{
    const Node& n = m_nodes[idx];
    ++m_stats.nodesTested;

    if (m_cullEnabled && m_frustum.Contains(n.box) == DISJOINT)
    {
        ++m_stats.nodesCulled;
        return;
    }

    const bool split = n.level > 0 &&
                       DistToBox(n.box, m_eye) < m_cfg.lodFactor * n.size;
    if (!split)
    {
        m_drawList.push_back(idx);
        return;
    }
    for (int k = 0; k < 4; ++k)
        SelectNode(n.child[k]);
}

// ─────────────────────────────────────────────────────────────────────────────
void Terrain::Update(const XMFLOAT4X4& view, const XMFLOAT4X4& proj,
                     const XMFLOAT3& eye, bool cullingEnabled)
{
    if (!m_cb) return;

    XMMATRIX V = XMLoadFloat4x4(&view);
    XMMATRIX P = XMLoadFloat4x4(&proj);

    // Константы камеры нужны всегда (даже при заморозке выбора узлов):
    // так видно, что реально отсечено, если улететь от «замороженной» камеры.
    m_eye = eye;
    XMFLOAT4X4 vpT;
    XMStoreFloat4x4(&vpT, XMMatrixTranspose(V * P));
    WriteCb(0, vpT);

    if (m_frozen && !m_drawList.empty())
        return;

    m_cullEnabled = cullingEnabled;

    // Фрустум камеры в мировых координатах (DirectXCollision)
    BoundingFrustum viewFrustum;
    BoundingFrustum::CreateFromMatrix(viewFrustum, P);
    viewFrustum.Transform(m_frustum, XMMatrixInverse(nullptr, V));

    m_stats = TerrainStats{};
    m_drawList.clear();
    SelectNode(m_root);

    // Список узлов -> GPU
    NodeGpu* dst = reinterpret_cast<NodeGpu*>(m_nodeMapped);
    for (size_t i = 0; i < m_drawList.size(); ++i)
    {
        const Node& n = m_nodes[m_drawList[i]];
        NodeGpu g{};
        g.originX = n.originX;
        g.originZ = n.originZ;
        g.size    = n.size;
        g.level   = (uint32_t)n.level;
        g.texX    = (uint32_t)n.ix * kNodeQuads;     // в mip-е `level` блок ix начинается с ix*G
        g.texY    = (uint32_t)n.iy * kNodeQuads;
        g.skirt   = n.skirt;
        dst[i] = g;

        ++m_stats.perLevel[(std::min)(n.level, 7)];
    }
    m_stats.nodesDrawn = (int)m_drawList.size();
    m_stats.triangles  = m_stats.nodesDrawn * (int)(kNodeQuads * kNodeQuads * 2);
    m_stats.drawCalls  = m_drawList.empty() ? 0 : 1;
}

// ─────────────────────────────────────────────────────────────────────────────
void Terrain::DrawGBuffer(ID3D12GraphicsCommandList* cmd, bool wireframe)
{
    if (m_drawList.empty()) return;

    ID3D12DescriptorHeap* heaps[] = { m_heap };
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(m_rootSig.Get());
    cmd->SetPipelineState(wireframe ? m_wirePSO.Get() : m_gbufPSO.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->IASetIndexBuffer(&m_ibv);
    cmd->SetGraphicsRootConstantBufferView(0, CbAddress(0));
    cmd->SetGraphicsRootDescriptorTable(1, m_srvGpu);
    // Один draw на все узлы: SV_InstanceID = номер узла в списке.
    cmd->DrawIndexedInstanced(m_indexCount, (UINT)m_drawList.size(), 0, 0, 0);
}

void Terrain::DrawShadow(ID3D12GraphicsCommandList* cmd, int cascade,
                         const XMFLOAT4X4& lightViewProjTransposed)
{
    if (m_drawList.empty() || cascade < 0 || cascade >= kCbSlots - 1) return;

    WriteCb(1 + cascade, lightViewProjTransposed);

    ID3D12DescriptorHeap* heaps[] = { m_heap };
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetGraphicsRootSignature(m_rootSig.Get());
    cmd->SetPipelineState(m_shadowPSO.Get());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->IASetIndexBuffer(&m_ibv);
    cmd->SetGraphicsRootConstantBufferView(0, CbAddress(1 + cascade));
    cmd->SetGraphicsRootDescriptorTable(1, m_srvGpu);
    cmd->DrawIndexedInstanced(m_indexCount, (UINT)m_drawList.size(), 0, 0, 0);
}
