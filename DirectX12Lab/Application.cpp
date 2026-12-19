#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "Application.h"
#include "WindowManager.h"
#include "InputHandler.h"
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <string>
#include <DirectXMath.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")

static uint64_t GetQpc()
{ LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return (uint64_t)t.QuadPart; }
static double GetQpf()
{ LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return (double)f.QuadPart; }

bool App::Initialize(HINSTANCE hInstance, int nCmdShow)
{
    try {
        m_window = new Window();
        m_input  = new Input();
        m_input->Reset();

        if (!m_window->Create(this, hInstance, nCmdShow, 1280, 720, L"DX12 Terrain"))
            return false;

        m_secondsPerTick = 1.0 / GetQpf();
        m_prevTick       = GetQpc();

        m_renderer = new RenderingSystem();

        RECT rc{};
        GetClientRect(m_window->GetHwnd(), &rc);
        uint32_t w = (uint32_t)(rc.right  - rc.left);
        uint32_t h = (uint32_t)(rc.bottom - rc.top);

        if (!m_renderer->Initialize(m_window->GetHwnd(), w, h))
            return false;

        // Стартовая камера над ландшафтом (позиция зависит от размера карты)
        m_renderer->GetTerrainStartCamera(m_camPos, m_camYaw, m_camPitch);

        return true;
    }
    catch (const std::exception& e) {
        std::string msg = "Initialization failed: "; msg += e.what();
        MessageBoxA(nullptr, msg.c_str(), "Error", MB_OK | MB_ICONERROR);
        return false;
    }
}

void App::Render() { if (m_renderer) m_renderer->Draw(); }

int App::Run()
{
    MSG msg{};
    while (!m_exitRequested)
    {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) { m_exitRequested = true; break; }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
        const uint64_t now = GetQpc();
        const double   dt  = (now - m_prevTick) * m_secondsPerTick;
        m_prevTick = now;
        Update(static_cast<float>(dt));
        Render();
    }
    return 0;
}

void App::Update(float dt)
{
    using namespace DirectX;

    if (m_input && m_input->IsKeyDown(VK_ESCAPE)) m_exitRequested = true;
    if (!m_input || !m_renderer) return;

    // ── Читаем текущие состояния хоткеев ─────────────────────────────────
    const bool f1    = m_input->IsKeyDown(VK_F1);
    const bool f2    = m_input->IsKeyDown(VK_F2);
    const bool f3    = m_input->IsKeyDown(VK_F3);
    const bool f5    = m_input->IsKeyDown('Z');
    const bool f6    = m_input->IsKeyDown(VK_F5);
    const bool f7    = m_input->IsKeyDown(VK_F6);
    // Новые хоткеи ландшафта. Прошлые состояния — static (Application.h не трогаем).
    const bool lodDbg   = m_input->IsKeyDown('L');
    const bool freezeK  = m_input->IsKeyDown('V');
    const bool modelK   = m_input->IsKeyDown('O');
    const bool lodUp    = m_input->IsKeyDown(VK_NEXT);    // PageDown — грубее (LOD ближе)
    const bool lodDown  = m_input->IsKeyDown(VK_PRIOR);   // PageUp   — детальнее
    static bool s_prevLodDbg = false, s_prevFreeze = false, s_prevModel = false;
    static bool s_prevLodUp = false, s_prevLodDown = false;
    // TAA: T — вкл/выкл, Y — режим отладки (полный / без clamp / без репроекции / без джиттера)
    const bool taaK     = m_input->IsKeyDown('T');
    const bool taaModeK = m_input->IsKeyDown('Y');
    static bool s_prevTaa = false, s_prevTaaMode = false;
    // Сила сглаживания: ↑/↓ — размер (амплитуда джиттера), →/← — доля истории
    const bool kUp    = m_input->IsKeyDown(VK_UP);
    const bool kDown  = m_input->IsKeyDown(VK_DOWN);
    const bool kRight = m_input->IsKeyDown(VK_RIGHT);
    const bool kLeft  = m_input->IsKeyDown(VK_LEFT);
    static bool s_prevUp = false, s_prevDown = false, s_prevRight = false, s_prevLeft = false;
    const bool tileUp   = m_input->IsKeyDown('M');
    const bool tileDown = m_input->IsKeyDown('N');
    const bool f4    = m_input->IsKeyDown(VK_F4);
    const bool plus  = m_input->IsKeyDown(VK_OEM_PLUS)  || m_input->IsKeyDown(VK_ADD);
    const bool minus = m_input->IsKeyDown(VK_OEM_MINUS) || m_input->IsKeyDown(VK_SUBTRACT);
    const bool rbrk  = m_input->IsKeyDown(VK_OEM_6);   // ]
    const bool lbrk  = m_input->IsKeyDown(VK_OEM_4);   // [

    // ── F1: frustum culling toggle ────────────────────────────────────────
    if (f1 && !m_prevF1)
    {
        m_renderer->ToggleFrustumCulling();
        if (!m_renderer->IsFrustumCullingOn() && m_renderer->IsOctreeCullingOn())
            m_renderer->ToggleOctreeCulling();
    }

    // ── F2: octree culling toggle ─────────────────────────────────────────
    if (f2 && !m_prevF2)
    {
        if (!m_renderer->IsFrustumCullingOn())
            m_renderer->ToggleFrustumCulling();
        m_renderer->ToggleOctreeCulling();
    }

    // ── F3: tessellation toggle ───────────────────────────────────────────
    if (f3 && !m_prevF3)
        m_renderer->ToggleTessellation();

    // ── F4: normal mapping toggle ─────────────────────────────────────────
    if (f4 && !m_prevF4)
        m_renderer->ToggleNormalMapping();

    // ── Z: wireframe toggle ─────────────────────────────────────────────
    if (f5 && !m_prevF5)
        m_renderer->ToggleWireframe();

    // ── F5: cycle post-effects ───────────────────────────────────────────
    if (f6 && !m_prevF6)
        m_renderer->CyclePostFx();

    // ── F6: debug cascade colours ─────────────────────────────────────────
    if (f7 && !m_prevF7)
        m_renderer->ToggleDebugCascades();

    // ── L: раскраска узлов по уровню LOD ──────────────────────────────────
    if (lodDbg && !s_prevLodDbg)
        m_renderer->ToggleTerrainLodDebug();

    // ── V: заморозить выбор узлов (LOD/culling) — можно облететь и увидеть,
    //       что именно отсекается ─────────────────────────────────────────
    if (freezeK && !s_prevFreeze)
        m_renderer->ToggleTerrainFreeze();

    // ── O: показать/скрыть модель из model.obj ────────────────────────────
    if (modelK && !s_prevModel)
        m_renderer->ToggleModel();

    // ── T: TAA вкл/выкл ───────────────────────────────────────────────────
    if (taaK && !s_prevTaa)
        m_renderer->ToggleTaa();

    // ── Y: режим TAA (для демонстрации, что делает каждая часть алгоритма) ─
    if (taaModeK && !s_prevTaaMode)
        m_renderer->CycleTaaMode();

    // ── ↑/↓: размер сглаживания TAA (шаг 0.25), →/←: доля истории ─────────
    if (kUp    && !s_prevUp)    m_renderer->AdjustTaaJitterScale(+0.25f);
    if (kDown  && !s_prevDown)  m_renderer->AdjustTaaJitterScale(-0.25f);
    if (kRight && !s_prevRight) m_renderer->AdjustTaaHistory(0.8f);    // больше истории
    if (kLeft  && !s_prevLeft)  m_renderer->AdjustTaaHistory(1.25f);   // меньше истории

    // ── Атмосфера (ЛР3) ───────────────────────────────────────────────────
    //  1/2 — сила Рэлея −/+     3/4 — сила Ми −/+      (держите клавишу: плавно)
    //  5/6 — высота солнца −/+  7/8 — азимут солнца −/+
    //  9/0 — экспозиция −/+     P — «чистая» ↔ «грязная»   H — атмосфера на объектах вкл/выкл
    {
        const bool k1 = m_input->IsKeyDown('1'), k2 = m_input->IsKeyDown('2');
        const bool k3 = m_input->IsKeyDown('3'), k4 = m_input->IsKeyDown('4');
        const bool k5 = m_input->IsKeyDown('5'), k6 = m_input->IsKeyDown('6');
        const bool k7 = m_input->IsKeyDown('7'), k8 = m_input->IsKeyDown('8');
        const bool k9 = m_input->IsKeyDown('9'), k0 = m_input->IsKeyDown('0');
        const bool kP = m_input->IsKeyDown('P'), kH = m_input->IsKeyDown('H');
        static bool s_prevP = false, s_prevH = false;

        if (k1) m_renderer->AdjustRayleigh(expf(-0.8f * dt));
        if (k2) m_renderer->AdjustRayleigh(expf( 0.8f * dt));
        if (k3) m_renderer->AdjustMie(expf(-1.2f * dt));
        if (k4) m_renderer->AdjustMie(expf( 1.2f * dt));
        if (k5) m_renderer->AdjustSunElevation(-30.f * dt);
        if (k6) m_renderer->AdjustSunElevation( 30.f * dt);
        if (k7) m_renderer->AdjustSunAzimuth(-40.f * dt);
        if (k8) m_renderer->AdjustSunAzimuth( 40.f * dt);
        if (k9) m_renderer->AdjustExposure(expf(-0.8f * dt));
        if (k0) m_renderer->AdjustExposure(expf( 0.8f * dt));

        if (kP && !s_prevP) m_renderer->ToggleAtmospherePreset();
        if (kH && !s_prevH) m_renderer->ToggleAtmosphereObjects();
        s_prevP = kP; s_prevH = kH;

        m_renderer->UpdateAtmosphere(dt);   // плавный переход пресета + свет/тени за солнцем
    }

    // ── PageUp / PageDown: дальность перехода между уровнями LOD ──────────
    if (lodDown && !s_prevLodDown)
        m_renderer->AdjustTerrainLod(1.15f);
    if (lodUp && !s_prevLodUp)
        m_renderer->AdjustTerrainLod(1.0f / 1.15f);

    // ── M / N : масштаб тайлинга теневой текстуры ─────────────────────────
    if (tileUp && !m_prevTileUp)
        m_renderer->AdjustShadowTexTiling(0.02f);
    if (tileDown && !m_prevTileDown)
        m_renderer->AdjustShadowTexTiling(-0.02f);

    // ── +/- : tessellation factor (near) ──────────────────────────────────
    if (plus && !m_prevPlus)
    {
        float f = std::min(m_renderer->GetTessFactorNear() + 1.f, 64.f);
        m_renderer->SetTessFactor(f, 1.f);
    }
    if (minus && !m_prevMinus)
    {
        float f = std::max(m_renderer->GetTessFactorNear() - 1.f, 1.f);
        m_renderer->SetTessFactor(f, 1.f);
    }

    // ── [ / ] : displacement scale ────────────────────────────────────────
    if (rbrk && !m_prevRBrk)
        m_renderer->SetDisplacementScale(m_renderer->GetDisplacementScale() + 1.f);
    if (lbrk && !m_prevLBrk)
        m_renderer->SetDisplacementScale(
            std::max(m_renderer->GetDisplacementScale() - 1.f, 0.f));

    // Сохраняем предыдущие состояния
    m_prevF1    = f1;
    m_prevF2    = f2;
    m_prevF3    = f3;
    m_prevF4    = f4;
    m_prevF5    = f5;
    m_prevF6    = f6;
    m_prevF7    = f7;
    s_prevLodDbg = lodDbg;  s_prevFreeze = freezeK;  s_prevModel = modelK;
    s_prevLodUp  = lodUp;   s_prevLodDown = lodDown;
    s_prevTaa    = taaK;    s_prevTaaMode = taaModeK;
    s_prevUp = kUp;  s_prevDown = kDown;  s_prevRight = kRight;  s_prevLeft = kLeft;
    m_prevTileUp      = tileUp;
    m_prevTileDown    = tileDown;
    m_prevPlus  = plus;
    m_prevMinus = minus;
    m_prevRBrk  = rbrk;
    m_prevLBrk  = lbrk;

    // ── Заголовок окна (~раз в 0.5 сек) ──────────────────────────────────
    static float s_fpsTime = 0.f; static int s_fpsFrames = 0;
    s_fpsTime += dt; ++s_fpsFrames;
    m_titleTimer += dt;
    if (m_titleTimer >= 0.5f && m_window)
    {
        m_titleTimer = 0.f;

        const char* cullMode = "No culling";
        if (m_renderer->IsFrustumCullingOn())
            cullMode = m_renderer->IsOctreeCullingOn()
                ? "Frustum+Octree" : "Frustum";

        static const char* kTaaModeNames[4] = { "ON", "ON no-clamp", "ON no-reproj", "ON no-jitter" };
        const char* taaText = m_renderer->IsTaaOn()
            ? kTaaModeNames[m_renderer->GetTaaMode() & 3] : "OFF";

        const int ap = m_renderer->GetAtmospherePreset();
        const char* atmoName = (ap == 0) ? "clean" : (ap == 1) ? "dirty" : "custom";

        const TerrainStats& ts = m_renderer->GetTerrainStats();
        const float fps = (s_fpsTime > 0.f) ? (float)s_fpsFrames / s_fpsTime : 0.f;
        s_fpsTime = 0.f; s_fpsFrames = 0;

        wchar_t title[768];
        swprintf_s(title,
            L"DX12 Terrain | FPS:%.0f | Nodes:%d (visited %d, culled %d) | Tris:%.2fM | Draws:%d | "
            L"Cull:%hs | LOD x%.1f%hs%hs | L0:%d L1:%d L2:%d L3:%d L4:%d | Wire:%hs | TAA:%hs (size %.2f, hist %.0f%%) | "
            L"Atm:%hs R%.2f M%.2f Sun %.0f/%.0f Haze:%hs Exp%.2f | "
            L"F1 Cull  L LodColor  V Freeze  PgUp/PgDn LOD  Z Wire  O Model  T TAA  Y TAAmode  Up/Down size  Left/Right hist  P clean/dirty  H haze  1-2 Rayl  3-4 Mie  5-6 SunEl  7-8 SunAz  9-0 Exp  Shift/Ctrl speed",
            fps, ts.nodesDrawn, ts.nodesTested, ts.nodesCulled,
            (double)ts.triangles / 1.0e6, ts.drawCalls,
            cullMode,
            m_renderer->GetTerrainLodFactor(),
            m_renderer->IsTerrainLodDebug() ? " [LodColor]" : "",
            m_renderer->IsTerrainFrozen()   ? " [FROZEN]"   : "",
            ts.perLevel[0], ts.perLevel[1], ts.perLevel[2], ts.perLevel[3], ts.perLevel[4],
            m_renderer->IsWireframeOn() ? "ON" : "OFF",
            taaText,
            m_renderer->GetTaaJitterScale(), m_renderer->GetTaaHistoryPercent(),
            atmoName, m_renderer->GetRayleighStrength(), m_renderer->GetMieStrength(),
            m_renderer->GetSunElevationDeg(), m_renderer->GetSunAzimuthDeg(),
            m_renderer->IsAtmosphereObjectsOn() ? "ON" : "OFF", m_renderer->GetExposure());

        SetWindowTextW(m_window->GetHwnd(), title);
    }

    // ── Движение камеры ───────────────────────────────────────────────────
    const bool rmb = m_input->IsKeyDown(VK_RBUTTON);
    if (rmb)
    {
        HWND hwnd = m_window ? m_window->GetHwnd() : nullptr;
        if (!hwnd) return;

        RECT rc{};
        GetClientRect(hwnd, &rc);
        POINT centerClient{ (rc.right-rc.left)/2, (rc.bottom-rc.top)/2 };
        POINT centerScreen = centerClient;
        ClientToScreen(hwnd, &centerScreen);

        if (m_justEnteredRmbLook)
        {
            SetCursorPos(centerScreen.x, centerScreen.y);
            m_justEnteredRmbLook = false;
            return;
        }

        POINT curScreen{};
        GetCursorPos(&curScreen);
        const int   dx = curScreen.x - centerScreen.x;
        const int   dy = curScreen.y - centerScreen.y;
        const float mouseSens = 0.005f;
        m_camYaw   += dx * mouseSens;
        m_camPitch -= dy * mouseSens;
        const float limit = XM_PIDIV2 - 0.1f;
        m_camPitch = std::clamp(m_camPitch, -limit, limit);
        SetCursorPos(centerScreen.x, centerScreen.y);
    }

    float speed = 200.0f;
    if (m_input->IsKeyDown(VK_SHIFT))   speed = 600.0f;
    if (m_input->IsKeyDown(VK_CONTROL)) speed = 2000.0f;   // быстрый облёт карты

    XMVECTOR fwd   = XMVector3Normalize(XMVectorSet(sinf(m_camYaw), 0.f, cosf(m_camYaw), 0.f));
    XMVECTOR right = XMVector3Normalize(XMVector3Cross(XMVectorSet(0,1,0,0), fwd));
    XMVECTOR up    = XMVectorSet(0,1,0,0);
    XMVECTOR move  = XMVectorZero();

    if (m_input->IsKeyDown('W')) move = XMVectorAdd(move, fwd);
    if (m_input->IsKeyDown('S')) move = XMVectorSubtract(move, fwd);
    if (m_input->IsKeyDown('D')) move = XMVectorAdd(move, right);
    if (m_input->IsKeyDown('A')) move = XMVectorSubtract(move, right);
    if (m_input->IsKeyDown('E')) move = XMVectorAdd(move, up);
    if (m_input->IsKeyDown('Q')) move = XMVectorSubtract(move, up);

    if (!XMVector3Equal(move, XMVectorZero()))
    {
        move = XMVector3Normalize(move);
        XMVECTOR pos = XMVectorSet(m_camPos.x, m_camPos.y, m_camPos.z, 1.f);
        pos = XMVectorAdd(pos, XMVectorScale(move, speed * dt));
        XMStoreFloat3(&m_camPos, pos);
    }

    m_renderer->SetCamera(m_camPos, m_camYaw, m_camPitch);
}

LRESULT App::HandleWindowMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg)
    {
    case WM_CLOSE:
    case WM_DESTROY:
        m_exitRequested = true;
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        if (m_input) m_input->OnKeyDown((uint32_t)wparam);
        return 0;
    case WM_KEYUP:
        if (m_input) m_input->OnKeyUp((uint32_t)wparam);
        return 0;
    case WM_RBUTTONDOWN:
        if (m_input) m_input->OnKeyDown(VK_RBUTTON);
        m_rmbLook = true;
        m_justEnteredRmbLook = true;
        GetCursorPos(&m_savedCursorPos);
        ShowCursor(FALSE); SetCapture(hwnd);
        return 0;
    case WM_RBUTTONUP:
        if (m_input) m_input->OnKeyUp(VK_RBUTTON);
        m_rmbLook = false;
        SetCursorPos(m_savedCursorPos.x, m_savedCursorPos.y);
        ShowCursor(TRUE); ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (m_input) m_input->OnMouseMove(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        return 0;
    case WM_SIZE:
    {
        uint32_t w = (uint32_t)LOWORD(lparam);
        uint32_t h = (uint32_t)HIWORD(lparam);
        if (w == 0 || h == 0) return 0;
        if (m_renderer) m_renderer->OnResize(w, h);
        return 0;
    }
    default:
        return DefWindowProc(hwnd, msg, wparam, lparam);
    }
}
