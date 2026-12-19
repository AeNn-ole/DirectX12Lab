#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <cstdint>
#include <vector>
#include <algorithm>
#include "ObjLoader.h"
#include "GBuffer.h"
#include "Octree.h"
#include "Terrain.h"

class RenderingSystem
{
public:
    bool Initialize(HWND hwnd, uint32_t width, uint32_t height);
    void Shutdown();
    void OnResize(uint32_t width, uint32_t height);
    void Draw();
    void SetCamera(const DirectX::XMFLOAT3& eyePos, float yaw, float pitch);

    // ── Culling toggles (сохраняем) ───────────────────────────────────────
    void ToggleFrustumCulling()  { m_frustumCullingEnabled = !m_frustumCullingEnabled; }
    void ToggleOctreeCulling()   { m_octreeCullingEnabled  = !m_octreeCullingEnabled;  }
    bool IsFrustumCullingOn()    const { return m_frustumCullingEnabled; }
    bool IsOctreeCullingOn()     const { return m_octreeCullingEnabled;  }
    int  GetVisibleCount()       const { return m_lastVisibleCount; }

    // ── Тесселяция ────────────────────────────────────────────────────────
    void  SetTessFactor(float nearF, float farF)
    { m_tessFactorNear = nearF; m_tessFactorFar = farF; }
    void  SetTessDistances(float dNear, float dFar)
    { m_tessDistNear = dNear; m_tessDistFar = dFar; }
    void  SetDisplacementScale(float s) { m_displacementScale = s; }
    void  ToggleNormalMapping()  { m_normalMappingEnabled  = !m_normalMappingEnabled; }
    void  ToggleTessellation()   { m_tessellationEnabled   = !m_tessellationEnabled;  }
    void  ToggleWireframe()      { m_wireframe = !m_wireframe; }
    void  SetPostFxMode(int m)   { m_postFxMode = m; }
    int   GetPostFxMode()        const { return m_postFxMode; }
    void  CyclePostFx()          { m_postFxMode = (m_postFxMode + 1) % 4; }
    void  ToggleDebugCascades()  { m_debugCascades = !m_debugCascades; }
    bool  IsDebugCascadesOn()    const { return m_debugCascades; }
    void  AdjustShadowTexTiling(float m) { m_shadowTexTiling = (std::max)(0.001f, m_shadowTexTiling + m); }
    float GetShadowTexTiling()   const { return m_shadowTexTiling; }

    // ── Ландшафт (ЛР «Ландшафт») ──────────────────────────────────────────
    void  ToggleTerrainLodDebug()    { m_terrain.ToggleDebugLod(); }
    bool  IsTerrainLodDebug()        const { return m_terrain.IsDebugLod(); }
    void  ToggleTerrainFreeze()      { m_terrain.ToggleFreeze(); }
    bool  IsTerrainFrozen()          const { return m_terrain.IsFrozen(); }
    void  AdjustTerrainLod(float mul) { m_terrain.AdjustLodFactor(mul); }
    float GetTerrainLodFactor()      const { return m_terrain.GetLodFactor(); }
    const TerrainStats& GetTerrainStats() const { return m_terrain.GetStats(); }
    void  GetTerrainStartCamera(DirectX::XMFLOAT3& pos, float& yaw, float& pitch) const
    { m_terrain.GetStartCamera(pos, yaw, pitch); }
    void  ToggleModel()              { m_drawModel = !m_drawModel; }
    bool  IsModelOn()                const { return m_drawModel; }

    // ── TAA (ЛР «Anti-Aliasing») ──────────────────────────────────────────
    void  ToggleTaa()                { m_taaEnabled = !m_taaEnabled; m_taaReset = true; }
    bool  IsTaaOn()                  const { return m_taaEnabled; }
    // 0 полный TAA | 1 без clamp истории | 2 без репроекции | 3 без джиттера
    void  CycleTaaMode()             { m_taaMode = (m_taaMode + 1) % 4; }
    int   GetTaaMode()               const { return m_taaMode; }

    // Сила сглаживания.
    //  * размер (амплитуда джиттера): 0 = нет сглаживания, 1 = стандарт (±0.5 пикселя),
    //    2 = ±1 пиксель: края мягче и сглаживание заметнее, но картинка чуть «мыльнее»
    //  * доля истории: чем она выше, тем больше кадров усредняется (сильнее и стабильнее,
    //    но дольше «догоняет» движение)
    void  AdjustTaaJitterScale(float delta)
    { m_taaJitterScale = (std::min)((std::max)(m_taaJitterScale + delta, 0.f), 3.f); }
    void  AdjustTaaHistory(float mulBlend)   // умножает вес ТЕКУЩЕГО кадра
    { m_taaBlend = (std::min)((std::max)(m_taaBlend * mulBlend, 0.02f), 0.5f); }
    float GetTaaJitterScale()        const { return m_taaJitterScale; }
    float GetTaaHistoryPercent()     const { return (1.f - m_taaBlend) * 100.f; }

    // ── Атмосфера (ЛР3 «Атмосферное рассеяние») ───────────────────────────
    // Пресеты: 0 = «чистая», 1 = «грязная» (много аэрозолей Ми). Переход плавный.
    void  SetAtmospherePreset(int preset);
    void  ToggleAtmospherePreset()   { SetAtmospherePreset(m_atmoPreset == 1 ? 0 : 1); }
    int   GetAtmospherePreset()      const { return m_atmoPreset; }       // -1 = значения подобраны вручную
    void  ToggleAtmosphereObjects()  { m_atmoOnObjects = !m_atmoOnObjects; }
    bool  IsAtmosphereObjectsOn()    const { return m_atmoOnObjects; }
    void  AdjustRayleigh(float mul);        // сила рассеяния Рэлея (множитель)
    void  AdjustMie(float mul);             // сила рассеяния Ми (множитель)
    void  AdjustSunElevation(float deg);    // высота солнца над горизонтом, градусы
    void  AdjustSunAzimuth(float deg);      // азимут солнца, градусы
    void  AdjustExposure(float mul);        // экспозиция tone mapping
    void  UpdateAtmosphere(float dt);       // плавный переход пресетов; свет и тени следуют за солнцем
    float GetRayleighStrength()      const { return m_atmo.rayleigh; }
    float GetMieStrength()           const { return m_atmo.mie; }
    float GetSunElevationDeg()       const { return m_sunElevDeg; }
    float GetSunAzimuthDeg()         const { return m_sunAzimDeg; }
    float GetExposure()              const { return m_exposure; }

    bool  IsTessellationOn()     const { return m_tessellationEnabled; }
    bool  IsNormalMappingOn()    const { return m_normalMappingEnabled; }
    bool  IsWireframeOn()        const { return m_wireframe; }
    float GetTessFactorNear()    const { return m_tessFactorNear; }
    float GetDisplacementScale() const { return m_displacementScale; }

private:
    bool CreateDevice();
    bool CreateCommandObjects();
    bool CreateSwapChain();
    bool CreateDescriptorHeaps();
    bool CreateRtvForBackBuffers();
    bool CreateDepthStencil();

    bool BuildShaders();
    bool BuildGeometry();
    bool BuildConstantBuffers();
    bool BuildDescriptorViews();
    bool BuildRootSignatures();
    bool BuildPSOs();
    void InitLights();

    void ComputeModelBounds();
    void ScatterInstances();
    void BuildOctree();

    void UpdateInstanceCB(int instIdx);
    void UpdateMaterialCB(int mi);
    void UpdateLightingCB();
    void CollectVisibleInstances();

    void GeometryPass();
    void LightingPass();

    bool LoadAndUploadTexture(const wchar_t* path,
                              Microsoft::WRL::ComPtr<ID3D12Resource>& outTex);
    void FlushCommandQueue();
    D3D12_CPU_DESCRIPTOR_HANDLE CurrentBackBufferRTV() const;
    ID3D12Resource*              CurrentBackBuffer()    const;
    void RecreateDepthSRV();
    bool CreateShadowMap();
    bool BuildShadowPSO();
    void UpdateCsmCascades();
    void ShadowPass();
    bool CreateShadowAreaTexture();

    // Пересоздать PSO при смене режима тесселяции
    void RebuildGeometryPSO();
    bool CreateHdrRT();
    bool BuildPostFxPSO();
    void PostFxPass(uint32_t srcSlot);   // srcSlot — слот SRV с картинкой для постобработки

    // ── TAA ───────────────────────────────────────────────────────────────
    bool     CreateTaaResources();   // две history-текстуры (ping-pong) + RTV + SRV
    bool     BuildTaaPSO();          // шейдер, корневая подпись, PSO, константный буфер
    void     UpdateJitter();         // m_projJ = m_proj + субпиксельный сдвиг
    uint32_t TaaPass(uint32_t srcSlot);   // resolve; читает srcSlot, возвращает слот SRV результата

    // ── Атмосфера ─────────────────────────────────────────────────────────
    bool     CreateAtmoResources();            // HDR-цель прохода атмосферы + RTV + SRV
    bool     BuildAtmoPSO();                   // шейдер, корневая подпись, PSO, константный буфер
    uint32_t AtmospherePass(uint32_t srcSlot); // небо + дымка; возвращает слот SRV результата
    DirectX::XMFLOAT3 SunDirection() const;            // единичный вектор НА солнце
    DirectX::XMFLOAT3 ComputeSunTransmittance() const; // ослабление солнечного света атмосферой (RGB)
    void     ApplySunToLights();               // Lights[0], направление теней

private:
    // ── Константы ─────────────────────────────────────────────────────────
    static constexpr uint32_t kSwapChainBufferCount = 2;
    static constexpr int      kMaxInstances         = 1;
    static constexpr int      kMaxLights            = 16;
    static constexpr int      kCsmCascades          = 4;
    static constexpr uint32_t kShadowMapSize         = 2048;

    // ─────────────────────────────────────────────────────────────────────
    // Раскладка дескрипторной кучи CBV/SRV (shader-visible):
    //
    //   [0  .. N-1 ]      CBV → PerMaterialCB слот i         (geom param[1])
    //   [N  .. 2N-1]      SRV → albedo-текстура материала i  (geom param[2])
    //   [2N .. 3N-1]      SRV → normal map материала i       (geom param[3])
    //   [3N .. 4N-1]      SRV → displacement map материала i (geom/DS param[4])
    //   [4N .. 4N+2]      SRV → G-Buffer (albedo, norm, spec) (light param[0])
    //   [4N+3]            SRV → глубина                        (light param[0]+3)
    //   [4N+4]            SRV → shadow map (CSM)
    //   [4N+5]            SRV → HDR RT (результат освещения)
    //   [4N+6]            SRV → текстура затенённых областей
    //   [4N+7 .. 4N+9]    SRV → ландшафт (карта высот, список узлов, цвет)
    //   [4N+10, 4N+11]    SRV → TAA history 0 и 1 (ping-pong)
    //   [4N+12]           SRV → результат прохода атмосферы
    // ─────────────────────────────────────────────────────────────────────

    // ── Вложенные структуры ───────────────────────────────────────────────
    struct InstanceData
    {
        DirectX::XMFLOAT4X4 World;
        DirectX::XMFLOAT3   Center;
        float               Radius;
    };

    struct alignas(16) PerInstanceCB
    {
        DirectX::XMFLOAT4X4 World;
        DirectX::XMFLOAT4X4 WorldViewProj;
        DirectX::XMFLOAT3   EyePosW;   float _pad0 = 0.f;
        DirectX::XMFLOAT3   LightDirW; float _pad1 = 0.f;
    };

    struct alignas(16) PerMaterialCB
    {
        DirectX::XMFLOAT4 Ambient;
        DirectX::XMFLOAT4 Diffuse;
        DirectX::XMFLOAT4 Specular;
        float SpecPower = 32.f; float _pad2[3] = {};

        float gTime;            float _padTime[3] = {};
        DirectX::XMFLOAT2 UVOffset{ 0.f, 0.f };
        DirectX::XMFLOAT2 UVTiling{ 1.f, 1.f };

        // ── Параметры тесселяции / displacement ──────────────────────────
        float TessFactorNear  = 8.f;   // макс. фактор тесселяции (рядом)
        float TessFactorFar   = 1.f;   // мин. фактор (далеко)
        float TessDistNear    = 10.f;  // дистанция «рядом»
        float TessDistFar     = 200.f; // дистанция «далеко»

        float DisplacementScale = 5.f; // амплитуда смещения по дисплейсменту
        int   EnableNormalMap   = 1;   // 1 = использовать normal map
        float _padTess[2]       = {};
    };

    struct alignas(16) Light
    {
        DirectX::XMFLOAT3 Position;   float Range     = 500.f;
        DirectX::XMFLOAT3 Direction;  float SpotAngle = 0.f;
        DirectX::XMFLOAT4 Color       { 1.f, 1.f, 1.f, 1.f };
        int               Type        = 0;
        float             _pad[3]     = {};
    };

    struct alignas(16) LightingConstants
    {
        DirectX::XMFLOAT4X4 InvViewProj;
        DirectX::XMFLOAT3   EyePosW; float _p0 = 0.f;
        DirectX::XMFLOAT2   ScreenSize;
        int                 NumLights = 0;
        float               _p1      = 0.f;
        DirectX::XMFLOAT3   CameraForward; float _p1b = 0.f;
        Light               Lights[kMaxLights];

        // CSM
        DirectX::XMFLOAT4X4 LightViewProj[kCsmCascades];
        DirectX::XMFLOAT4   CascadeFarPlanes;   // x,y,z,w = far plane 0..3
        int                 NumCascades   = 0;
        int                 DebugCascades = 0;
        float               _p2[2]        = {};
        float               ShadowMapSize = (float)kShadowMapSize;
        float               ShadowBias    = 0.005f;
        float               ShadowTexTiling = 0.1f;
        float               _p3[1]        = {};
    };

    // Данные одного каскада
    struct CsmCascade
    {
        DirectX::XMFLOAT4X4 LightViewProj;
        float                FarPlane;     // дистанция в world units (от камеры)
    };

    struct GpuMaterial
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        Microsoft::WRL::ComPtr<ID3D12Resource> normalMap;
        Microsoft::WRL::ComPtr<ID3D12Resource> dispMap;
    };

    // ── Состояние ─────────────────────────────────────────────────────────
    bool     m_initialized  = false;
    HWND     m_hwnd         = nullptr;
    uint32_t m_width        = 0;
    uint32_t m_height       = 0;

    // ── D3D12 ─────────────────────────────────────────────────────────────
    Microsoft::WRL::ComPtr<IDXGIFactory4>             m_factory;
    Microsoft::WRL::ComPtr<ID3D12Device>              m_device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue>        m_cmdQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    m_cmdAlloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    Microsoft::WRL::ComPtr<ID3D12Fence>               m_fence;
    uint64_t m_fenceValue = 0;
    HANDLE   m_fenceEvent = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain>  m_swapChain;
    Microsoft::WRL::ComPtr<ID3D12Resource>  m_swapChainBuffers[kSwapChainBufferCount];
    uint32_t m_currBackBuffer = 0;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_cbvSrvHeap;

    uint32_t m_rtvDescriptorSize    = 0;
    uint32_t m_dsvDescriptorSize    = 0;
    uint32_t m_cbvSrvDescriptorSize = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_depthStencilBuffer;
    D3D12_VIEWPORT m_viewport{};
    D3D12_RECT     m_scissorRect{};

    GBuffer m_gbuffer;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_geometryRootSig;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_lightingRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_geometryPSO;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_lightingPSO;

    // Шейдеры geometry pass (VS/HS/DS/PS)
    Microsoft::WRL::ComPtr<ID3DBlob> m_gbVS, m_gbHS, m_gbDS, m_gbPS;
    Microsoft::WRL::ComPtr<ID3DBlob> m_lightVS, m_lightPS;

    // 4 компонента: POSITION, NORMAL, TANGENT, TEXCOORD
    D3D12_INPUT_ELEMENT_DESC m_inputLayout[4]{};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_vertexBufferGPU;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_indexBufferGPU;
    D3D12_VERTEX_BUFFER_VIEW m_vbv{};
    D3D12_INDEX_BUFFER_VIEW  m_ibv{};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_instanceCB;
    uint8_t* m_mappedInstanceCB   = nullptr;
    uint32_t m_instanceCBByteSize = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_materialCB;
    uint8_t* m_mappedMaterialCB   = nullptr;
    uint32_t m_materialCBByteSize = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_lightingCB;
    uint8_t* m_mappedLightingCB   = nullptr;

    // ── Shadow Map (Texture2DArray, kCsmCascades слоёв) ───────────────────
    Microsoft::WRL::ComPtr<ID3D12Resource>       m_shadowMap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_shadowDsvHeap; // 4 DSV
    CsmCascade  m_cascades[kCsmCascades]{};

    Microsoft::WRL::ComPtr<ID3D12RootSignature>  m_shadowRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  m_shadowPSO;
    Microsoft::WRL::ComPtr<ID3DBlob>             m_shadowVS;

    Microsoft::WRL::ComPtr<ID3D12Resource>       m_shadowCB; // per-instance light CB
    uint8_t*                                     m_mappedShadowCB = nullptr;

    bool  m_debugCascades = false;

    // ═══════════════════════════════════════════════════════════════════
    // Ландшафт — квадродерево + карта высот из тайлов (см. Terrain.h)
    // ═══════════════════════════════════════════════════════════════════
    Terrain m_terrain;
    bool    m_drawModel = false;   // модель из model.obj; по умолчанию скрыта (клавиша O)

    // ── Текстура для затенённых областей (доп. задание) ───────────────────
    // Полностью заменяет цвет пикселя там, где shadowFactor близок к 0.
    // SRV кладётся в cbvSrvHeap слот [4N+6], читается в Lighting.hlsl как t5.
    Microsoft::WRL::ComPtr<ID3D12Resource> m_shadowTex;
    float m_shadowTexTiling = 0.1f; // масштаб world-space UV для тайлинга

    ObjModel                 m_model;
    std::vector<GpuMaterial> m_gpuMaterials;
    uint32_t                 m_numMaterials = 0;

    std::vector<InstanceData> m_instances;
    DirectX::XMFLOAT3         m_modelCenter{ 0.f, 0.f, 0.f };
    float                     m_modelRadius = 1.f;

    // ── Culling ───────────────────────────────────────────────────────────
    bool             m_frustumCullingEnabled = true;
    bool             m_octreeCullingEnabled  = false;
    FrustumPlanes    m_frustumPlanes{};
    Octree           m_octree;
    std::vector<int> m_visibleIndices;
    int              m_lastVisibleCount = 0;

    // ── Камера / свет ─────────────────────────────────────────────────────
    DirectX::XMFLOAT4X4 m_view{};
    DirectX::XMFLOAT4X4 m_proj{};
    DirectX::XMFLOAT3   m_eyePos{ 0.5f, 4.f, -5.f };
    DirectX::XMFLOAT3   m_lightDir{ 0.8f, -0.5f, 0.4f };

    float m_totalTime = 0.f;
    Light m_lights[kMaxLights]{};
    int   m_numLights = 0;

    // ── Параметры тесселяции (CPU-сторона) ───────────────────────────────
    bool  m_tessellationEnabled  = true;
    bool  m_normalMappingEnabled = true;
    bool  m_wireframe            = false;
    float m_tessFactorNear       = 8.f;
    float m_tessFactorFar        = 1.f;
    float m_tessDistNear         = 10.f;
    float m_tessDistFar          = 200.f;
    float m_displacementScale    = 5.f;

    // Wireframe PSO для визуальной проверки тесселяции (Z)
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_geometryWirePSO;

    // ── Post-process ──────────────────────────────────────────────────────
    // HDR RT — промежуточный таргет: lighting пишет сюда, post-fx читает
    Microsoft::WRL::ComPtr<ID3D12Resource>      m_hdrRT;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_hdrRtvHeap; // отдельная куча RTV
    // SRV для hdrRT лежит в m_cbvSrvHeap в слоте [4N+4]
    D3D12_CPU_DESCRIPTOR_HANDLE m_hdrRtv{};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_postFxRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_postFxPSO;
    Microsoft::WRL::ComPtr<ID3DBlob>            m_postVS, m_postPS;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_postFxCB;
    uint8_t* m_mappedPostFxCB = nullptr;

    int   m_postFxMode    = 0;     // 0=off 1=fisheye 2=VHS 3=both
    float m_fishStrength  = 0.5f;
    float m_vhsStrength   = 1.0f;

    struct alignas(16) PostFxConstants
    {
        float gTime;
        int   gMode;
        float gFishStrength;
        float gVhsStrength;
        float gExposure;          // tone mapping (PostFx.hlsl)
        float _padExp[3];
    };

    // ═══════════════════════════════════════════════════════════════════
    // TAA — Temporal Anti-Aliasing (см. Taa.hlsl)
    // ═══════════════════════════════════════════════════════════════════
    static constexpr int kTaaJitterSamples = 8;   // длина последовательности Холтона

    bool  m_taaEnabled   = true;
    int   m_taaMode      = 0;       // см. CycleTaaMode()
    bool  m_taaReset     = true;    // истории нет -> в этом кадре берём только текущий
    int   m_taaCur       = 0;       // в какую из двух history-текстур пишем в этом кадре
    int   m_jitterIndex  = 0;
    float m_taaBlend     = 0.1f;    // вес текущего кадра (остальное — история)
    float m_taaJitterScale = 1.0f;  // множитель амплитуды джиттера (размер сглаживания)
    float m_taaClampGamma = 1.25f;  // ширина коробки variance clipping

    DirectX::XMFLOAT4X4 m_projJ{};          // проекция С джиттером (G-буфер, освещение)
    DirectX::XMFLOAT4X4 m_prevViewProj{};   // view*proj БЕЗ джиттера прошлого кадра
    DirectX::XMFLOAT2   m_jitterPx{ 0.f, 0.f }; // текущий сдвиг в пикселях (для отладки)

    Microsoft::WRL::ComPtr<ID3D12Resource>       m_taaHistory[2];
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_taaRtvHeap;       // 2 RTV
    D3D12_CPU_DESCRIPTOR_HANDLE                  m_taaRtv[2]{};

    Microsoft::WRL::ComPtr<ID3D12RootSignature>  m_taaRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  m_taaPSO;
    Microsoft::WRL::ComPtr<ID3DBlob>             m_taaVS, m_taaPS;
    Microsoft::WRL::ComPtr<ID3D12Resource>       m_taaCB;
    uint8_t*                                     m_mappedTaaCB = nullptr;

    // ═══════════════════════════════════════════════════════════════════
    // Атмосфера (см. Atmosphere.hlsl)
    // ═══════════════════════════════════════════════════════════════════
    // Физические константы модели. 1 единица сцены = 1 метр.
    static constexpr float kPlanetRadius  = 6371000.f;   // радиус Земли, м
    static constexpr float kAtmoHeight    = 60000.f;     // толщина атмосферы, м
    static constexpr float kScaleHeightR  = 8400.f;      // шкала высот Рэлея (лекция, сл. 27)
    static constexpr float kScaleHeightM  = 1250.f;      // шкала высот Ми     (лекция, сл. 27)
    static constexpr float kMieBase       = 2.0e-5f;     // β Ми при «силе» 1.0, 1/м (лёгкая дымка, сл. 21)
    static constexpr float kSunIntensity  = 20.f;        // яркость солнца в расчёте рассеяния
    static constexpr float kSunDirect     = 1.6f;        // яркость прямого света на объектах (Lighting)

    struct AtmoParams
    {
        float rayleigh   = 1.0f;    // множитель к физическому β Рэлея
        float mie        = 0.5f;    // множитель к kMieBase (количество аэрозолей)
        float mieG       = 0.80f;   // анизотропия фазовой функции Ми
        float mieAlbedo  = 0.98f;   // альбедо однократного рассеяния Ми (1 = нет поглощения)
    };
    AtmoParams m_atmo{};            // текущие значения (плавно движутся к цели)
    AtmoParams m_atmoTarget{};      // целевые значения пресета
    int   m_atmoPreset    = 0;      // 0 чистая, 1 грязная, -1 свои
    bool  m_atmoOnObjects = true;   // атмосферная перспектива на объектах
    float m_sunElevDeg    = 35.f;   // высота солнца
    float m_sunAzimDeg    = 150.f;  // азимут солнца (0 = +Z, 90 = +X)
    float m_exposure      = 1.0f;

    Microsoft::WRL::ComPtr<ID3D12Resource>       m_atmoRT;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_atmoRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE                  m_atmoRtv{};
    Microsoft::WRL::ComPtr<ID3D12RootSignature>  m_atmoRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState>  m_atmoPSO;
    Microsoft::WRL::ComPtr<ID3DBlob>             m_atmoVS, m_atmoPS;
    Microsoft::WRL::ComPtr<ID3D12Resource>       m_atmoCB;
    uint8_t*                                     m_mappedAtmoCB = nullptr;

    // Раскладка должна совпадать с cbuffer AtmoCB в Atmosphere.hlsl
    struct alignas(16) AtmoConstants
    {
        DirectX::XMFLOAT4X4 InvViewProj;                                  // транспонирована
        DirectX::XMFLOAT3 EyePos;      float PlanetRadius;
        DirectX::XMFLOAT3 SunDir;      float AtmoHeight;
        DirectX::XMFLOAT3 BetaR;       float ScaleHeightR;
        DirectX::XMFLOAT3 BetaMScat;   float ScaleHeightM;
        DirectX::XMFLOAT3 BetaMExt;    float MieG;
        float SunIntensity;
        float SunDisk;
        int   ApplyToObjects;
        int   ViewSamples;
        int   LightSamples;
        float GroundAlbedo;
        float EyeAltitude;
        float _pad;
    };

    // Раскладка должна совпадать с cbuffer TaaCB в Taa.hlsl
    struct alignas(16) TaaConstants
    {
        DirectX::XMFLOAT4X4 InvViewProjJit;   // транспонирована
        DirectX::XMFLOAT4X4 ViewProj;         // транспонирована, без джиттера
        DirectX::XMFLOAT4X4 PrevViewProj;     // транспонирована, без джиттера
        DirectX::XMFLOAT2   ScreenSize;
        DirectX::XMFLOAT2   InvScreenSize;
        float               Blend;
        int                 Reset;
        int                 Mode;
        float               ClampGamma;
    };
};
