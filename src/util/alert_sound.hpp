#pragma once

namespace slinky::sound {

// Short alert sounds synthesized in memory (no files, no Windows system sounds).
enum class Style : int {
    Double = 0, // Two short, identical soft pulses ("bip-bip").
    Chime = 1,  // Two soft rising notes.
    Pling = 2,  // One bright note, like a note block.
    Bell = 3,   // A small bell with a long, gentle ring.
    Pop = 4,    // A very short, low bubble.
};
inline constexpr const char* kStyleNames[] = {"Double", "Chime", "Pling", "Bell", "Pop"};
inline constexpr int kStyleCount = 5;

// `pitch` multiplies every frequency (1.0 = normal); `volume` is 0..1.
// Plays asynchronously and returns at once; a new sound cuts the previous one.
void play(Style style, float pitch, float volume) noexcept;

} // namespace slinky::sound
