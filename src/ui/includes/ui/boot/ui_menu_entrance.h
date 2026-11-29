#pragma once
#include <stdint.h>

// Pure, addressable plans: a boot seed fixes every origin, delay and duration.
// Sampling a later frame never consumes randomness or depends on draw order.
namespace UIMenuEntrance
{
    // Overlap text with growing outlines; 1.5 s is a ceiling, not a hold time.
    enum { MaxDurationMs = 1500, FrameEndMs = 980, RopeEndMs = 1150,
           FillStartMs = 1000, FillEndMs = 1180, DurationMs = FillEndMs,
           TextStartMs = FrameEndMs*2063/10000 }; // Cubic ease-out reaches 50% at t ~= .2063.
    enum { HudTitle = 0x10000, HudTime, HudBus, HudTimer, HudPomodoro,
           PaperPage, PaperStatus, MenuTextBase = 0x20000 };

    struct Span { float low, high; bool visible; };
    struct RopeGrowth { Span spans[3]; unsigned count; };

    inline uint32_t Hash(uint32_t value)
    {
        value ^= value >> 16; value *= 0x7feb352dU;
        value ^= value >> 15; value *= 0x846ca68bU;
        return value ^ (value >> 16);
    }
    inline float Unit(uint32_t seed, uint32_t key, uint32_t channel)
    {
        return (Hash(seed ^ key*0x9e3779b9U ^ channel*0x85ebca6bU) & 65535U) / 65535.0f;
    }
    inline float EaseOut(float t)
    {
        if (t <= 0) return 0;
        if (t >= 1) return 1;
        const float remaining = 1-t;
        return 1-remaining*remaining*remaining;
    }
    inline float Progress(float ms, float start, float end)
    {
        return EaseOut((ms-start)/(end-start));
    }
    inline Span Expand(float origin, float progress, bool visible)
    {
        if (progress >= 1) { const Span full = {0,1,visible}; return full; }
        const float radius = (origin > .5f ? origin : 1-origin)*progress;
        Span result = {origin-radius > 0 ? origin-radius : 0,
                       origin+radius < 1 ? origin+radius : 1, visible};
        return result;
    }
    inline Span Line(uint32_t seed, uint32_t key, float ms)
    {
        const float start = Unit(seed,key,0)*200;
        const float duration = 500+Unit(seed,key,1)*280;
        return Expand(Unit(seed,key,2), Progress(ms,start,start+duration), ms>=start);
    }
    inline uint32_t LineKey(int x0, int y0, int x1, int y1, uint16_t color)
    {
        const uint32_t a = (uint16_t)x0 | ((uint32_t)(uint16_t)y0 << 16);
        const uint32_t b = (uint16_t)x1 | ((uint32_t)(uint16_t)y1 << 16);
        return Hash(a) ^ Hash(b+0x51ed270bU) ^ Hash(color);
    }
    inline float Text(uint32_t seed, uint32_t key, float ms)
    {
        const float start = TextStartMs+Unit(seed,key,3)*140;
        const float duration = 180+Unit(seed,key,4)*140;
        const float end = start+duration < DurationMs ? start+duration : DurationMs;
        return Progress(ms,start,end);
    }
    inline RopeGrowth Rope(uint32_t seed, unsigned strand, float ms)
    {
        const uint32_t key = 0x30000+strand*17;
        RopeGrowth result;
        result.count = 1+Hash(seed ^ key)%3;
        for (unsigned point=0; point<result.count; ++point)
        {
            const uint32_t pointKey = key+point+1;
            const float origin = (point+Unit(seed,pointKey,5))/result.count;
            const float start = 80+Unit(seed,pointKey,6)*140;
            const float duration = 600+Unit(seed,pointKey,7)*300;
            result.spans[point] = Expand(origin,Progress(ms,start,start+duration),ms>=start);
        }
        return result;
    }
    inline bool Contains(const RopeGrowth &growth, float position)
    {
        for (unsigned i=0; i<growth.count; ++i)
            if (growth.spans[i].visible && position>=growth.spans[i].low && position<=growth.spans[i].high)
                return true;
        return false;
    }
}
