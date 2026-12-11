// ═══════════════════════════════════════════════════════════════════════════
// Taa.hlsl — Temporal Anti-Aliasing (resolve-проход)
//
// Где стоит в кадре:
//   тени -> G-буфер -> освещение (HDR) -> [ TAA ] -> PostFx -> экран
//
// Идея TAA в трёх строках:
//   1) каждый кадр камеру чуть-чуть «трясём» (jitter, на CPU), поэтому один и
//      тот же пиксель в разных кадрах видит разные точки сцены (субпиксели);
//   2) результат прошлых кадров хранится в буфере истории; для текущего пикселя
//      мы находим, где эта точка сцены была в прошлом кадре (репроекция);
//   3) смешиваем: ~10% нового кадра + ~90% истории. Так за ~10 кадров
//      накапливается усреднение по многим субпиксельным выборкам = сглаживание.
//   Чтобы история не давала «призраков» (ghosting), её цвет ограничивается
//   диапазоном цветов 3x3 окрестности текущего кадра (neighborhood clamp).
//
// Регистры: t0 текущий HDR | t1 глубина | t2 история | b0 TaaCB | s0 linear | s1 point
// ═══════════════════════════════════════════════════════════════════════════

Texture2D<float4> gCurrent : register(t0);   // результат освещения (линейный HDR)
Texture2D<float>  gDepth   : register(t1);   // глубина текущего кадра (R24_UNORM -> .r в [0..1])
Texture2D<float4> gHistory : register(t2);   // результат TAA прошлого кадра

SamplerState gLinearClamp : register(s0);

cbuffer TaaCB : register(b0)
{
    // Все матрицы загружены на CPU транспонированными (как везде в проекте),
    // в шейдере используем mul(вектор, матрица).
    float4x4 gInvViewProjJit;   // обратная к (view * proj С джиттером): ровно та же, что в Lighting
    float4x4 gViewProj;         // view * proj БЕЗ джиттера, текущий кадр
    float4x4 gPrevViewProj;     // view * proj БЕЗ джиттера, прошлый кадр
    float2   gScreenSize;       // в пикселях
    float2   gInvScreenSize;
    float    gBlend;            // вес ТЕКУЩЕГО кадра (0.1 = 10%)
    int      gReset;            // 1 = истории нет (первый кадр, resize, переключение) -> берём только текущий
    int      gMode;             // 0 полный TAA | 1 без clamp | 2 без репроекции | 3 без джиттера (CPU)
    float    gClampGamma;       // ширина «коробки» variance clipping (обычно 1.0..1.5)
};

struct VSOut
{
    float4 PosH : SV_POSITION;
    float2 UV   : TEXCOORD0;
};

// Полноэкранный треугольник без вершинного буфера (тот же приём, что в PostFx.hlsl)
VSOut VSMain_Taa(uint vertexID : SV_VertexID)
{
    float2 pos[3] = { float2(-1.f, 3.f), float2(-1.f,-1.f), float2(3.f,-1.f) };
    float2 uv[3]  = { float2( 0.f,-1.f), float2( 0.f, 1.f), float2(2.f, 1.f) };
    VSOut o;
    o.PosH = float4(pos[vertexID], 0.f, 1.f);
    o.UV   = uv[vertexID];
    return o;
}

// ─────────────────────────────────────────────────────────────────────────────
// Яркость и «взвешивание по яркости» (luminance weighting, Karis).
//
// Проблема HDR: один очень яркий пиксель (блик) при обычном усреднении
// перевешивает всё остальное и даёт мерцание. Поэтому перед смешиванием сжимаем
// цвет: c' = c / (1 + luma(c)). Яркие значения приглушаются, и смешивание
// ведёт себя так, как если бы оно шло уже после тональной компрессии.
// После смешивания делаем обратное преобразование.
// ─────────────────────────────────────────────────────────────────────────────
float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

float3 ToWeighted(float3 c)   { return c / (1.f + Luma(c)); }
float3 FromWeighted(float3 c) { return c / max(1.f - Luma(c), 1e-3f); }

// ─────────────────────────────────────────────────────────────────────────────
// Вектор движения пикселя p с глубиной d (в UV-пространстве).
// Сцена статична, двигается только камера, поэтому отдельный буфер скоростей
// не нужен: мировую позицию точки восстанавливаем из глубины и проецируем её
// двумя камерами — текущей и прошлой (обе БЕЗ джиттера).
//   velocity = UV_в_прошлом_кадре - UV_в_текущем_кадре
// Если из обеих проекций убрать джиттер, то он не попадает в историю и не
// «ползёт» по картинке.
// ─────────────────────────────────────────────────────────────────────────────
float2 ClipToUV(float4 clip)
{
    float2 ndc = clip.xy / clip.w;
    return float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
}

float2 ComputeVelocity(int2 p, float d)
{
    float2 uv  = (float2(p) + 0.5f) * gInvScreenSize;
    float4 ndc = float4(uv.x * 2.f - 1.f, 1.f - uv.y * 2.f, d, 1.f);

    // Мировая позиция — через матрицу С джиттером: именно с ней растеризовался G-буфер
    float4 world = mul(ndc, gInvViewProjJit);
    world /= world.w;

    float2 curUV  = ClipToUV(mul(world, gViewProj));
    float2 prevUV = ClipToUV(mul(world, gPrevViewProj));
    return prevUV - curUV;
}

// ─────────────────────────────────────────────────────────────────────────────
// Выборка истории фильтром Catmull-Rom (5 билинейных выборок вместо 16).
// Обычная билинейная выборка при репроекции каждый кадр чуть размывает картинку,
// а накопление за много кадров превращает это в сильную мыльность.
// Catmull-Rom сохраняет резкость.
// ─────────────────────────────────────────────────────────────────────────────
float3 SampleHistoryCatmullRom(float2 uv)
{
    float2 pos    = uv * gScreenSize;
    float2 center = floor(pos - 0.5f) + 0.5f;     // центр ближайшего текселя
    float2 f      = pos - center;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    // Веса Catmull-Rom для 4 текселей по каждой оси
    float2 w0 = -0.5f * f3 +        f2 - 0.5f * f;
    float2 w1 =  1.5f * f3 - 2.5f * f2 + 1.0f;
    float2 w2 = -1.5f * f3 + 2.0f * f2 + 0.5f * f;
    float2 w3 =  0.5f * f3 - 0.5f * f2;

    // Средние два текселя объединяем в одну билинейную выборку
    float2 w12 = w1 + w2;
    float2 p12 = center + w2 / w12;
    float2 p0  = center - 1.f;
    float2 p3  = center + 2.f;

    p0  *= gInvScreenSize;
    p3  *= gInvScreenSize;
    p12 *= gInvScreenSize;

    float4 result =
        float4(gHistory.SampleLevel(gLinearClamp, float2(p12.x, p0.y ), 0).rgb, 1.f) * (w12.x * w0.y ) +
        float4(gHistory.SampleLevel(gLinearClamp, float2(p0.x , p12.y), 0).rgb, 1.f) * (w0.x  * w12.y) +
        float4(gHistory.SampleLevel(gLinearClamp, float2(p12.x, p12.y), 0).rgb, 1.f) * (w12.x * w12.y) +
        float4(gHistory.SampleLevel(gLinearClamp, float2(p3.x , p12.y), 0).rgb, 1.f) * (w3.x  * w12.y) +
        float4(gHistory.SampleLevel(gLinearClamp, float2(p12.x, p3.y ), 0).rgb, 1.f) * (w12.x * w3.y );

    // Угловые выборки отброшены, поэтому нормируем на сумму весов.
    // Отрицательные лепестки Catmull-Rom могут дать чуть отрицательный цвет.
    return max(result.rgb / result.a, 0.f);
}

// ─────────────────────────────────────────────────────────────────────────────
// Приведение цвета истории к коробке [mn, mx] (clip, а не clamp).
// Clamp по каждой компоненте портит оттенок. Clip тянет цвет к центру коробки по
// прямой и останавливается на её границе, поэтому оттенок сохраняется лучше.
// ─────────────────────────────────────────────────────────────────────────────
float3 ClipToBox(float3 mn, float3 mx, float3 hist)
{
    float3 c = 0.5f * (mn + mx);
    float3 e = 0.5f * (mx - mn) + 1e-5f;
    float3 v = hist - c;
    float3 a = abs(v / e);
    float  m = max(a.x, max(a.y, a.z));
    return (m > 1.f) ? c + v / m : hist;
}

// ─────────────────────────────────────────────────────────────────────────────
float4 PSMain_Taa(VSOut pin) : SV_TARGET
{
    const int2 px = int2(pin.PosH.xy);
    const int2 maxPx = int2(gScreenSize) - 1;

    float3 curRaw = gCurrent.Load(int3(px, 0)).rgb;

    // Первый кадр / истории нет: просто отдаём текущий кадр
    if (gReset != 0)
        return float4(curRaw, 1.f);

    // ── 1. Обход окрестности 3x3: статистика цвета и ближайший пиксель ────
    float3 sum = 0.f, sum2 = 0.f;
    float3 cmin = 1e9f, cmax = -1e9f;
    float  closestDepth = 2.f;
    int2   closestPx    = px;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = clamp(px + int2(dx, dy), int2(0, 0), maxPx);

            float3 c = ToWeighted(gCurrent.Load(int3(q, 0)).rgb);
            sum  += c;
            sum2 += c * c;
            cmin  = min(cmin, c);
            cmax  = max(cmax, c);

            // Меньшая глубина = ближе к камере
            float d = gDepth.Load(int3(q, 0));
            if (d < closestDepth) { closestDepth = d; closestPx = q; }
        }
    }

    // ── 2. Вектор движения по БЛИЖАЙШЕМУ пикселю окрестности (depth dilation).
    // На краю объекта берём движение того, что ближе: так силуэт не «размазывается»
    // историей фона.
    float2 velocity = (gMode == 2) ? float2(0.f, 0.f)
                                   : ComputeVelocity(closestPx, closestDepth);

    float2 uv        = (float2(px) + 0.5f) * gInvScreenSize;
    float2 historyUV = uv + velocity;

    // История вышла за экран — доверять нечему
    if (any(historyUV < 0.f) || any(historyUV > 1.f))
        return float4(curRaw, 1.f);

    // ── 3. История: Catmull-Rom, затем в «взвешенное» пространство ────────
    float3 hist = ToWeighted(SampleHistoryCatmullRom(historyUV));
    float3 cur  = ToWeighted(curRaw);

    // ── 4. Ограничение истории окрестностью текущего кадра ────────────────
    if (gMode != 1)
    {
        // Variance clipping (Salvi): коробка = среднее ± gamma * сигма.
        // Дополнительно не выходим за реальные min/max окрестности.
        float3 mean  = sum  / 9.f;
        float3 sigma = sqrt(max(sum2 / 9.f - mean * mean, 0.f));
        float3 boxMin = max(mean - gClampGamma * sigma, cmin);
        float3 boxMax = min(mean + gClampGamma * sigma, cmax);
        hist = ClipToBox(boxMin, boxMax, hist);
    }

    // ── 5. Смешивание (в «взвешенном» пространстве) и обратно в HDR ───────
    float3 result = lerp(hist, cur, gBlend);
    return float4(FromWeighted(result), 1.f);
}
