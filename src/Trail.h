#pragma once

// The way walked: where the character has been lately, a point every few steps, per world space (and per interior) -
// kept in the SKSE co-save (Fog.cpp holds its callbacks) while the setting is on.
namespace Trail
{
    void Update(RE::PlayerCharacter* a_player, RE::FormID a_space);  // main thread, every frame
    void Clear();                                                    // the menu: all of it forgotten

    struct Dot
    {
        RE::NiPoint3 pos;
        float        age = 0.0f;  // 0: just now, 1: the oldest shown
    };
    // the last a_length units of the way walked in a_space, a dot every a_step units (each stays where it is as the way goes on)
    std::vector<Dot> Dots(RE::FormID a_space, float a_step, float a_length);

    // the co-save
    inline constexpr std::uint32_t kRecord = 'TRAL';
    void                           Save(SKSE::SerializationInterface* a_intfc);
    void                           Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version, std::uint32_t a_length);
    void                           Revert();
}
