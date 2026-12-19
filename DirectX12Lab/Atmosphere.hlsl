// ═══════════════════════════════════════════════════════════════════════════
// Atmosphere.hlsl — атмосферное рассеяние (ЛР3): цвет неба + атмосферная
// перспектива на объектах. Однократное рассеяние Рэлея и Ми, ray marching.
//
// Где стоит в кадре:
//   тени -> G-буфер -> освещение (ЛИНЕЙНЫЙ HDR) -> [ АТМОСФЕРА ] -> TAA -> PostFx
//   (tone mapping теперь в конце, в PostFx.hlsl: атмосфера смешивается до него)
//
// Что делает полноэкранный проход для каждого пикселя:
//   * глубина >= 1 (геометрии нет) -> это НЕБО:
//        цвет = рассеянный свет вдоль всего луча до края атмосферы (+ диск солнца)
//   * глубина < 1 -> ОБЪЕКТ на расстоянии s от камеры (восстановлено из глубины):
//        цвет = цвет_объекта * Ft + Lin   (Хоффман–Притам, слайд 23)
//        Ft  = exp(-τ)  — ослабление по закону Бугера–Ламберта–Бера
//        Lin — свет, рассеянный в сторону камеры на пути длиной s
//     За поверхностью ничего не считается: луч заканчивается на ней.
//   Небо и объекты используют ОДНУ и ту же функцию Scatter() и одни и те же
//   параметры среды, поэтому дымка на дальних объектах совпадает с цветом неба.
//
// Единицы: 1 единица сцены = 1 метр. Все коэффициенты — в 1/м.
// Модель планеты: камера всегда над «своей» точкой планеты; считаем в системе
// координат с центром в центре планеты: камера в (0, R + h, 0).
// ═══════════════════════════════════════════════════════════════════════════

Texture2D<float4> gScene : register(t0);   // результат освещения (линейный HDR)
Texture2D<float>  gDepth : register(t1);   // глубина (R24 -> .r в [0..1])

cbuffer AtmoCB : register(b0)
{
    float4x4 gInvViewProj;               // та же матрица, что в Lighting (с джиттером TAA)

    float3   gEyePos;     float gPlanetRadius;   // R, м
    float3   gSunDir;     float gAtmoHeight;     // направление НА солнце; толщина атмосферы, м
    float3   gBetaR;      float gScaleHeightR;   // рассеяние Рэлея 1/м (RGB); шкала высот, м
    float3   gBetaMScat;  float gScaleHeightM;   // рассеяние Ми 1/м; шкала высот, м
    float3   gBetaMExt;   float gMieG;           // экстинкция Ми = рассеяние / альбедо; g
    float    gSunIntensity;                      // яркость солнца в атмосфере
    float    gSunDisk;                           // множитель яркости диска солнца
    int      gApplyToObjects;                    // 1 = атмосферная перспектива на объектах
    int      gViewSamples;                       // точек вдоль луча камеры
    int      gLightSamples;                      // точек вдоль луча к солнцу
    float    gGroundAlbedo;                      // альбедо «земли» за краем ландшафта
    float    gEyeAltitude;                       // высота камеры над уровнем моря, м
    float    _pad;
};

static const float PI = 3.14159265f;

struct VSOut
{
    float4 PosH : SV_POSITION;
    float2 UV   : TEXCOORD0;
};

VSOut VSMain_Atmo(uint vertexID : SV_VertexID)
{
    float2 pos[3] = { float2(-1.f, 3.f), float2(-1.f,-1.f), float2(3.f,-1.f) };
    float2 uv[3]  = { float2( 0.f,-1.f), float2( 0.f, 1.f), float2(2.f, 1.f) };
    VSOut o;
    o.PosH = float4(pos[vertexID], 0.f, 1.f);
    o.UV   = uv[vertexID];
    return o;
}

// ─────────────────────────────────────────────────────────────────────────────
// Фазовые функции.  cosT = dot(направление_взгляда, направление_на_солнце).
// Свет идёт от солнца по -sun и после рассеяния летит к камере по -dir, поэтому
// угол рассеяния между ними имеет косинус dot(sun, dir): при взгляде НА солнце
// cosT = 1 (рассеяние вперёд, там пик Ми).
// ─────────────────────────────────────────────────────────────────────────────
float PhaseRayleigh(float c)
{
    return 3.0f / (16.0f * PI) * (1.0f + c * c);
}

// Хеньи–Гринстейн (слайд 13): g -> 1 = узкий пик вперёд, g = 0 = изотропно
float PhaseMie(float c, float g)
{
    float g2 = g * g;
    return (1.0f - g2) / (4.0f * PI * pow(max(1.0f + g2 - 2.0f * g * c, 1e-4f), 1.5f));
}

// Плотность воздуха на высоте h: exp(-h/H) — отдельно для молекул и аэрозолей
float2 Density(float h)
{
    h = max(h, 0.0f);
    return float2(exp(-h / gScaleHeightR), exp(-h / gScaleHeightM));
}

// ─────────────────────────────────────────────────────────────────────────────
// Оптическая глубина (интеграл плотности) от точки p до края атмосферы по
// направлению на солнце. Умножив на β, получаем τ для закона Бугера–Ламберта–Бера.
// p — в системе координат с центром в центре планеты.
// Возвращает (Рэлей, Ми). Если солнце закрыто планетой — огромное значение (T = 0).
// ─────────────────────────────────────────────────────────────────────────────
float2 SunOpticalDepth(float3 p)
{
    float r  = length(p);
    float mu = dot(p, gSunDir) / r;                    // косинус угла к местной вертикали
    float s  = sqrt(saturate(1.0f - mu * mu));

    // Луч к солнцу уходит вниз и попадает в планету -> солнце за горизонтом
    if (mu < 0.0f && r * s < gPlanetRadius)
        return float2(1e9f, 1e9f);

    // Длина пути до верха атмосферы (разность квадратов — без потери точности float)
    float rt   = gPlanetRadius + gAtmoHeight;
    float tTop = -r * mu + sqrt(max((rt - r * s) * (rt + r * s), 0.0f));

    float2 od = 0.0f;
    [loop]
    for (int i = 0; i < gLightSamples; ++i)
    {
        // Точки сгущены к началу луча (u^2): там плотность воздуха выше
        float u  = (i + 0.5f) / gLightSamples;
        float t  = tTop * u * u;
        float dt = tTop * 2.0f * u / gLightSamples;
        float3 q = p + gSunDir * t;
        od += Density(length(q) - gPlanetRadius) * dt;
    }
    return od;
}

// ─────────────────────────────────────────────────────────────────────────────
// Ray marching по лучу камеры длиной tEnd.
//   inscatter     — добавленный (рассеянный в сторону камеры) свет, линейный HDR
//   transmittance — Ft = exp(-τ) на всём пути камера -> конец луча
// curve: 1 = равномерные точки (объекты), 2 = сгущены у камеры (небо, длинный луч)
// ─────────────────────────────────────────────────────────────────────────────
void Scatter(float3 dir, float tEnd, float curve,
             out float3 inscatter, out float3 transmittance)
{
    float3 o = float3(0.0f, gPlanetRadius + gEyeAltitude, 0.0f);   // камера в коорд. планеты

    float cosT   = dot(dir, gSunDir);
    float phaseR = PhaseRayleigh(cosT);
    float phaseM = PhaseMie(cosT, gMieG);

    float2 odCam = 0.0f;           // накопленная оптическая глубина камера -> текущая точка
    float3 sumR  = 0.0f;
    float3 sumM  = 0.0f;

    [loop]
    for (int i = 0; i < gViewSamples; ++i)
    {
        float u  = (i + 0.5f) / gViewSamples;
        float t  = tEnd * pow(u, curve);
        float dt = tEnd * curve * pow(u, curve - 1.0f) / gViewSamples;

        float3 p = o + dir * t;
        float2 rho = Density(length(p) - gPlanetRadius);          // (Рэлей, Ми)

        // Глубина до центра отрезка: половина текущего шага добавляется отдельно
        float2 odHere = odCam + 0.5f * rho * dt;
        odCam += rho * dt;

        // Свет от солнца до этой точки ослаблен на своём пути, и затем ещё на
        // пути от точки до камеры (закон Бугера–Ламберта–Бера для Рэлея и Ми)
        float2 odSun = SunOpticalDepth(p);
        float3 tau = gBetaR    * (odHere.x + odSun.x)
                   + gBetaMExt * (odHere.y + odSun.y);
        float3 T = exp(-tau);

        sumR += T * (rho.x * dt);
        sumM += T * (rho.y * dt);
    }

    // Внутреннее рассеяние: β_рассеяния * фазовая функция * свет, дошедший до точки
    inscatter = gSunIntensity * (gBetaR * phaseR * sumR + gBetaMScat * phaseM * sumM);

    // Ослабление на всём пути
    transmittance = exp(-(gBetaR * odCam.x + gBetaMExt * odCam.y));
}

// ─────────────────────────────────────────────────────────────────────────────
float4 PSMain_Atmo(VSOut pin) : SV_TARGET
{
    const int2 px   = int2(pin.PosH.xy);
    float3 scene    = gScene.Load(int3(px, 0)).rgb;
    float  depth    = gDepth.Load(int3(px, 0));

    // Мировая позиция точки на луче (на дальней плоскости, если геометрии нет)
    float2 uv  = pin.UV;
    float4 ndc = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    float4 wp  = mul(ndc, gInvViewProj);
    float3 world = wp.xyz / wp.w;

    float3 toPoint = world - gEyePos;
    float  dist    = length(toPoint);
    float3 dir     = toPoint / dist;

    // Расстояние до выхода из атмосферы (камера внутри неё)
    float R   = gPlanetRadius;
    float h0  = gEyeAltitude;
    float b   = (R + h0) * dir.y;                                   // dot(o, dir)
    float cTop = (h0 - gAtmoHeight) * (2.0f * R + h0 + gAtmoHeight); // |o|^2 - (R+H)^2 < 0
    float tTop = -b + sqrt(max(b * b - cTop, 0.0f));

    // ── Геометрия: атмосферная перспектива ────────────────────────────────
    if (depth < 1.0f)
    {
        if (gApplyToObjects == 0)
            return float4(scene, 1.0f);            // сравнение «с атмосферой / без»

        float3 ins, T;
        Scatter(dir, min(dist, tTop), 1.0f, ins, T);   // луч заканчивается на поверхности
        return float4(scene * T + ins, 1.0f);
    }

    // ── Небо ──────────────────────────────────────────────────────────────
    // Если луч идёт вниз и упирается в планету (за краем ландшафта) —
    // он заканчивается на «земле», а не на краю атмосферы
    float cGround = h0 * (2.0f * R + h0);               // |o|^2 - R^2
    float discG   = b * b - cGround;
    bool  hitGround = (dir.y < 0.0f) && (discG > 0.0f);
    float tEnd = hitGround ? min(-b - sqrt(discG), tTop) : tTop;

    float3 ins, T;
    Scatter(dir, tEnd, 2.0f, ins, T);
    float3 color = ins;

    if (hitGround)
    {
        // Простая освещённая «земля»: Ламберт * солнце, ослабленное по пути к ней
        float3 pg   = float3(0.0f, R + h0, 0.0f) + dir * tEnd;
        float3 up   = normalize(pg);
        float  cosz = saturate(dot(up, gSunDir));
        float2 odS  = SunOpticalDepth(pg);
        float3 Ts   = exp(-(gBetaR * odS.x + gBetaMExt * odS.y));
        float3 ground = gGroundAlbedo * gSunIntensity / PI * cosz * Ts;
        color += ground * T;
    }
    else
    {
        // Диск солнца: очень яркий, ослаблен атмосферой (краснеет у горизонта)
        float cosd = dot(dir, gSunDir);
        float disk = saturate((cosd - 0.99995f) / 0.00005f);
        color += disk * gSunDisk * gSunIntensity * 100.0f * T;
    }
    return float4(color, 1.0f);
}
