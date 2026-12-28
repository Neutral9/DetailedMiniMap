#pragma once

// Where the maps' light comes from as the game's sun moves on: it stays a while, then glides to where the sun is now, and
// the shadows with it (every step of it is a picture drawn, standing still is none). The light's colour goes the same way.
struct SunGlide
{
    using Dir = std::array<float, 3>;
    static constexpr float kStep = 0.9990f;   // cos 2.5 degrees: how far the sun goes before the light follows
    static constexpr float kDusk = 0.08f;     // ...and how far on the dusk
    static constexpr float kShort = 2.0f;     // seconds such a step takes...
    static constexpr float kLong = 4.0f;      // ...and a long way (the sun down, the night's light on)
    static constexpr float kAway = 1.0f;      // not looked at for this long (a load, a wait, the map off): there at once

    Dir    now{ -0.4511f, 0.5514f, 0.7018f };
    float  night = 0.0f;  // 0 the sun's light .. 1 the moon's
    Dir    from{}, goal{};
    float  nightFrom = 0.0f, nightGoal = 0.0f;
    double began = 0.0, last = -1.0e9;
    float  takes = 0.0f;  // 0: not gliding

    static float Dot(const Dir& a_a, const Dir& a_b) { return a_a[0] * a_b[0] + a_a[1] * a_b[1] + a_a[2] * a_b[2]; }

    // a_live: small moves followed at once. True: a new glide (or jump) began
    bool Step(const Dir& a_sun, float a_night, bool a_live, double a_time)
    {
        const bool away = a_time - last > kAway;
        last = a_time;
        const bool darker = std::abs(a_night - night) > kDusk || (a_night != night && (a_night <= 0.0f || a_night >= 1.0f));
        const bool apart = Dot(now, a_sun) < kStep || darker;
        if (away) {
            takes = 0.0f;
            if (apart || a_live) {
                now = a_sun;
                night = a_night;
            }
            return apart;
        }
        bool started = false;
        if (takes <= 0.0f) {
            if (!apart) {
                if (a_live) {
                    now = a_sun;
                    night = a_night;
                }
                return false;
            }
            from = now;
            goal = a_sun;
            nightFrom = night;
            nightGoal = a_night;
            began = a_time;
            takes = Dot(now, a_sun) < 0.98f ? kLong : kShort;
            started = true;
        }
        const float t = std::clamp(static_cast<float>(a_time - began) / takes, 0.0f, 1.0f);
        if (t >= 1.0f) {
            now = goal;
            night = nightGoal;
            takes = 0.0f;
            return started;
        }
        const float k = t * t * (3.0f - 2.0f * t);
        night = nightFrom + (nightGoal - nightFrom) * k;
        for (int i = 0; i < 3; ++i) {
            now[i] = from[i] + (goal[i] - from[i]) * k;
        }
        const float length = std::sqrt(Dot(now, now));  // never near nought: both are well over the horizon
        for (auto& n : now) {
            n /= length;
        }
        return started;
    }
};
