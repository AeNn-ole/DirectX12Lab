#pragma once
// ═══════════════════════════════════════════════════════════════════════════
// Terrain — большой ландшафт: карта высот из тайлов + квадродерево LOD +
// frustum culling по AABB узлов + шторки (skirts) против трещин.
//
// Как это устроено (коротко, подробности — в Terrain.cpp):
//   * Карта высот (terrain/heightmap.png либо тайлы tile_<x>_<y>.png,
//     16-bit grayscale) собирается на CPU в общий массив и заливается в
//     Texture2DArray R16_UNORM: слой L — это прореженная (каждый 2^L-й
//     отсчёт) копия уровня 0. Поэтому вершины грубого LOD в точности
//     совпадают с вершинами детального.
//   * Размер карты: 2^k + 1 отсчёт (1025, 2049, ... — так экспортирует
//     World Machine, крайние отсчёты общие) либо 2^k (тогда последняя
//     строка/столбец достраивается повтором края).
//   * Необязательная цветовая карта terrain/colormap.png накладывается
//     на весь ландшафт по мировым XZ.
//   * Квадродерево: лист = блок kNodeQuads x kNodeQuads клеток карты.
//     Родитель покрывает 2x2 потомка. У ВСЕХ узлов один и тот же меш
//     (сетка + шторки по краю), а высоты вершинный шейдер читает из mip-а
//     с номером уровня узла (programmable vertex fetch, VB не нужен).
//   * Каждый кадр: обход дерева -> список узлов -> один instanced draw.
//     Узел делится на 4 ребёнка, если расстояние до его AABB меньше
//     lodFactor * размер_узла. Узлы вне фрустума отбрасываются целиком.
// ═══════════════════════════════════════════════════════════════════════════
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl.h>
#include <d3d12.h>
#include <DirectXMath.h>
#include <DirectXCollision.h>
#include <cstdint>
#include <string>
#include <vector>

struct TerrainStats
{
    int nodesDrawn  = 0;    // узлов в списке отрисовки
    int nodesTested = 0;    // узлов, посещённых при обходе дерева
    int nodesCulled = 0;    // отсечённых по фрустуму поддеревьев
    int triangles   = 0;    // треугольников поверхности (без шторок)
    int drawCalls   = 0;    // вызовов Draw за один проход
    int perLevel[8] = {};   // сколько узлов каждого уровня LOD (0 = самый детальный)
};

class Terrain
{
public:
    // Сетка узла: kNodeQuads x kNodeQuads клеток. Не меняйте без пересчёта
    // карты: размер карты должен быть степенью двойки и кратен этому числу.
    static constexpr uint32_t kNodeQuads = 64;

    struct Config
    {
        std::string dir        = "terrain"; // heightmap.png | tile_<x>_<y>.png | colormap.png
        float worldSize        = 4096.0f;   // сторона ландшафта в мировых единицах
        float heightScale      = 600.0f;    // высота рельефа (от самой низкой до самой высокой точки)
        bool  normalizeHeights = true;      // растянуть высоты карты на весь диапазон 16 бит
        float lodFactor        = 2.0f;      // делим узел, если dist < lodFactor * size
        float skirtSamples     = 6.0f;      // глубина шторки в шагах сетки узла
    };

    ~Terrain();

    // srvFirstSlot — первый из ТРЁХ подряд идущих слотов в srvHeap:
    //   slot+0: t0 = карта высот (Texture2DArray, слой = уровень LOD)
    //   slot+1: t1 = StructuredBuffer<NodeData> (список узлов кадра)
    //   slot+2: t2 = цветовая карта (Texture2D) или пустой дескриптор
    bool Init(ID3D12Device* device,
              ID3D12CommandQueue* queue,
              ID3D12CommandAllocator* alloc,
              ID3D12GraphicsCommandList* cmd,
              ID3D12DescriptorHeap* srvHeap,
              uint32_t srvDescSize,
              uint32_t srvFirstSlot);

    // Выбор узлов (LOD + culling) и обновление констант. Вызывать до записи
    // команд кадра. cullingEnabled = false -> фрустум не проверяется.
    void Update(const DirectX::XMFLOAT4X4& view,
                const DirectX::XMFLOAT4X4& proj,
                const DirectX::XMFLOAT3&   eye,
                bool cullingEnabled);

    // Нужны: корневая подпись/PSO/куча выставляются внутри. Рендер-таргеты,
    // viewport и scissor выставляет вызывающий.
    void DrawGBuffer(ID3D12GraphicsCommandList* cmd, bool wireframe);
    void DrawShadow (ID3D12GraphicsCommandList* cmd, int cascade,
                     const DirectX::XMFLOAT4X4& lightViewProjTransposed);

    // ── Управление / отладка ──────────────────────────────────────────────
    void  ToggleDebugLod()         { m_debugLod = !m_debugLod; }
    bool  IsDebugLod()       const { return m_debugLod; }
    void  ToggleFreeze()           { m_frozen = !m_frozen; }
    bool  IsFrozen()         const { return m_frozen; }
    void  AdjustLodFactor(float mul);
    float GetLodFactor()     const { return m_cfg.lodFactor; }
    const TerrainStats& GetStats() const { return m_stats; }
    float GetWorldSize()     const { return m_worldSize; }
    float GetHeightScale()   const { return m_cfg.heightScale; }
    int   GetMapSize()       const { return (int)m_cells; }   // клеток по стороне
    int   GetMaxLevel()      const { return m_maxLevel; }
    void  GetStartCamera(DirectX::XMFLOAT3& pos, float& yaw, float& pitch) const;

private:
    struct Node
    {
        int   level = 0, ix = 0, iy = 0;
        int   child[4] = { -1, -1, -1, -1 };
        float originX = 0.f, originZ = 0.f, size = 0.f;
        float skirt = 0.f;
        DirectX::BoundingBox box;
    };

    void LoadHeights();                       // heightmap.png / тайлы -> m_heights
    void LoadColormap();                      // colormap.png (необязательно)
    int  BuildNode(int level, int ix, int iy);
    void SelectNode(int idx);
    void UploadResources(ID3D12CommandQueue* q, ID3D12CommandAllocator* a,
                         ID3D12GraphicsCommandList* c);
    void BuildPipeline();
    D3D12_GPU_VIRTUAL_ADDRESS CbAddress(int slot) const;
    void WriteCb(int slot, const DirectX::XMFLOAT4X4& viewProjT);

    Config m_cfg;
    ID3D12Device* m_device = nullptr;
    ID3D12DescriptorHeap* m_heap = nullptr;
    D3D12_GPU_DESCRIPTOR_HANDLE m_srvGpu{};
    uint32_t m_srvDescSize = 0;

    // данные карты
    std::vector<uint16_t> m_heights;          // m_texSize^2, строка z растёт вместе с мировым Z
    uint32_t m_texSize  = 0;                  // отсчётов по стороне (= m_cells + 1)
    uint32_t m_cells    = 0;                  // клеток по стороне (степень двойки)
    int      m_maxLevel = 0;
    float    m_worldSize = 0.f;
    float    m_spacing   = 1.f;               // мировых единиц между соседними отсчётами уровня 0
    std::vector<uint8_t> m_colorPixels;       // RGBA8, строка 0 = «север» (+Z)
    uint32_t m_colorW = 0, m_colorH = 0;
    bool     m_hasColor = false;
    DirectX::XMFLOAT2 m_origin{ 0.f, 0.f };   // мировой XZ угла карты (карта центрирована в нуле)

    // квадродерево
    std::vector<Node> m_nodes;
    int m_root = -1;

    // выбор узлов
    DirectX::BoundingFrustum m_frustum;
    DirectX::XMFLOAT3 m_eye{ 0.f, 0.f, 0.f };
    bool m_cullEnabled = true;
    bool m_frozen = false;
    bool m_debugLod = false;
    std::vector<int> m_drawList;
    TerrainStats m_stats;

    // GPU
    Microsoft::WRL::ComPtr<ID3D12Resource> m_heightTex;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_colorTex;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_nodeBuf;      // upload, persistently mapped
    uint8_t* m_nodeMapped = nullptr;
    uint32_t m_nodeCapacity = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_indexBuf;
    D3D12_INDEX_BUFFER_VIEW m_ibv{};
    uint32_t m_indexCount = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_cb;           // upload, persistently mapped
    uint8_t* m_cbMapped = nullptr;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_gbufPSO, m_wirePSO, m_shadowPSO;
};
