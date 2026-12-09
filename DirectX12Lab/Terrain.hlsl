// ═══════════════════════════════════════════════════════════════════════════
// Terrain.hlsl — ландшафт на квадродереве (ЛР «Ландшафт»)
//
// Вершинного буфера НЕТ. Один и тот же меш рисуется для каждого узла
// квадродерева одним instanced-вызовом:
//   SV_InstanceID -> номер узла в gNodes (t1)
//   SV_VertexID   -> индекс из IB; из него (x, z) клетки сетки узла
//
// Сетка узла — (G+3) x (G+3) вершин, где G = gNodeQuads:
//   gx = 0 и gx = G+2 (также gz) — «шторки»: копия соседней краевой вершины,
//   опущенная вниз на node.skirt. Они закрывают трещины между соседними
//   узлами разных уровней LOD.
//
// Высоты: Texture2DArray R16_UNORM, слой L = каждый 2^L-й отсчёт уровня 0,
// поэтому узел уровня L читает слой L (Load, без фильтрации, без sRGB).
// Цвет (необязательно): Texture2D, одна на весь ландшафт, UV по мировым XZ.
//
// Регистры: b0 TerrainCB | t0 карта высот | t1 список узлов | t2 цвет | s0
// ═══════════════════════════════════════════════════════════════════════════

cbuffer TerrainCB : register(b0)
{
    float4x4 gViewProj;                    // транспонирована на CPU (как остальные CB)
    float3   gEyePos;  float gHeightScale;
    uint     gCells;   uint  gNodeQuads; uint gDebugLod; uint gHasColor;
    float2   gOrigin;  float gWorldSize; float gPad;     // мировой XZ угла карты, сторона карты
};

struct NodeData
{
    float2 origin;      // мировой XZ угла узла
    float  size;        // мировая сторона узла
    uint   level;       // уровень LOD == mip карты высот
    uint2  texOrigin;   // первый отсчёт узла в слое `level`
    float  skirt;       // глубина шторки
    float  _pad;
};

Texture2DArray<float>      gHeight : register(t0);
StructuredBuffer<NodeData> gNodes  : register(t1);
Texture2D<float4>          gColor  : register(t2);
SamplerState               gSamp   : register(s0);

// ── Чтение высоты [0..1] с зажимом к границам слоя ────────────────────────
// На уровне L отсчётов (cells >> L) + 1, последний индекс = cells >> L.
float LoadH(int2 t, uint level)
{
    int lim = (int)(gCells >> level);
    t = clamp(t, int2(0, 0), int2(lim, lim));
    return gHeight.Load(int4(t, (int)level, 0));
}

struct VertexInfo
{
    float3 pos;
    float3 normal;
    float  h01;
};

// Строит мировую позицию (и, если нужно, нормаль) вершины сетки узла.
VertexInfo BuildVertex(uint vid, NodeData n, bool withNormal)
{
    const int V  = (int)gNodeQuads + 3;
    const int gx = (int)vid % V;
    const int gz = (int)vid / V;
    const bool skirt = (gx == 0) || (gz == 0) || (gx == V - 1) || (gz == V - 1);

    // Внутренний индекс отсчёта узла 0..G; шторка берёт индекс ближайшего краевого
    const int sx = clamp(gx - 1, 0, (int)gNodeQuads);
    const int sz = clamp(gz - 1, 0, (int)gNodeQuads);
    const int2 t = int2(n.texOrigin) + int2(sx, sz);

    const float step = n.size / (float)gNodeQuads;     // шаг сетки узла в мире
    const float h = LoadH(t, n.level);

    VertexInfo o;
    o.h01 = h;
    o.pos = float3(n.origin.x + sx * step,
                   h * gHeightScale - (skirt ? n.skirt : 0.0f),
                   n.origin.y + sz * step);

    o.normal = float3(0, 1, 0);
    if (withNormal)
    {
        // нормаль поля высот по центральным разностям в том же слое:
        // N ~ (-df/dx, 1, -df/dz),  df = dh * S / (2 * step)
        float hl = LoadH(t + int2(-1, 0), n.level);
        float hr = LoadH(t + int2( 1, 0), n.level);
        float hd = LoadH(t + int2(0, -1), n.level);
        float hu = LoadH(t + int2(0,  1), n.level);
        o.normal = normalize(float3((hl - hr) * gHeightScale,
                                    2.0f * step,
                                    (hd - hu) * gHeightScale));
    }
    return o;
}

// ── Цвета уровней LOD для отладки ─────────────────────────────────────────
static const float3 kLodColors[8] =
{
    float3(0.90, 0.20, 0.20),   // 0 — самый детальный
    float3(0.95, 0.60, 0.15),
    float3(0.95, 0.90, 0.20),
    float3(0.30, 0.80, 0.30),
    float3(0.20, 0.75, 0.85),
    float3(0.25, 0.40, 0.95),
    float3(0.65, 0.30, 0.90),
    float3(0.90, 0.40, 0.75),
};

float3 LodColor(uint level) { return kLodColors[min(level, 7u)]; }

// ═══════════════════════════════════════════════════════════════════════════
// G-Buffer pass
// ═══════════════════════════════════════════════════════════════════════════
struct VSOut
{
    float4 posH    : SV_POSITION;
    float3 posW    : TEXCOORD0;
    float3 normalW : TEXCOORD1;
    float  h01     : TEXCOORD2;
    nointerpolation uint level : TEXCOORD3;
};

VSOut VSMain(uint vid : SV_VertexID, uint inst : SV_InstanceID)
{
    NodeData n = gNodes[inst];
    VertexInfo v = BuildVertex(vid, n, true);

    VSOut o;
    o.posW    = v.pos;
    o.normalW = v.normal;
    o.h01     = v.h01;
    o.level   = n.level;
    o.posH    = mul(float4(v.pos, 1.0f), gViewProj);
    return o;
}

struct GBufferOut
{
    float4 Albedo   : SV_TARGET0;   // RGB = цвет
    float4 Normal   : SV_TARGET1;   // XYZ = нормаль в world space (float16)
    float4 Specular : SV_TARGET2;   // RGB = Ks, A = Ns/255
};

GBufferOut PSMain(VSOut i)
{
    float3 N = normalize(i.normalW);
    float3 col;

    if (gHasColor != 0)
    {
        // цветовая карта из генератора: одна текстура на весь ландшафт.
        // Строка 0 картинки = «север» (+Z), поэтому v = 1 - z_норм.
        float2 uv = float2((i.posW.x - gOrigin.x) / gWorldSize,
                           1.0f - (i.posW.z - gOrigin.y) / gWorldSize);
        col = gColor.Sample(gSamp, uv).rgb;
    }
    else
    {
        // Простая процедурная раскраска по высоте и уклону
        float slope = 1.0f - N.y;                // 0 — плоско, 1 — отвесно
        float3 lowland = float3(0.20, 0.36, 0.11);
        float3 upland  = float3(0.28, 0.30, 0.14);
        float3 rock    = float3(0.38, 0.35, 0.32);
        float3 snow    = float3(0.93, 0.95, 0.98);

        col = lerp(lowland, upland, smoothstep(0.15, 0.55, i.h01));
        col = lerp(col, rock, smoothstep(0.16, 0.34, slope));
        float snowMask = smoothstep(0.62, 0.78, i.h01) * (1.0f - smoothstep(0.28, 0.50, slope));
        col = lerp(col, snow, snowMask);
    }

    if (gDebugLod != 0)
        col = LodColor(i.level);

    GBufferOut o;
    o.Albedo   = float4(col, 1.0f);
    o.Normal   = float4(N, 0.0f);
    o.Specular = float4(0.04, 0.04, 0.04, 8.0f / 255.0f);
    return o;
}

// Wireframe-режим: рисуем прямо в back buffer, цвет = цвет уровня LOD
float4 PSWire(VSOut i) : SV_TARGET
{
    return float4(LodColor(i.level), 1.0f);
}

// ═══════════════════════════════════════════════════════════════════════════
// Shadow pass — только глубина; gViewProj здесь = матрица каскада
// ═══════════════════════════════════════════════════════════════════════════
float4 VSShadow(uint vid : SV_VertexID, uint inst : SV_InstanceID) : SV_POSITION
{
    NodeData n = gNodes[inst];
    VertexInfo v = BuildVertex(vid, n, false);
    return mul(float4(v.pos, 1.0f), gViewProj);
}
