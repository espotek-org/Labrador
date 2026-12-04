#pragma once

#include <string>

// The scope's rate tier (firmware 0x0011 on): how many bytes each 1 ms USB
// frame carries, chosen by the alternate setting the stream is started on.
// It sets the top sample rate of every input mode:
//   Tier500   CH1 alone 500 kS/s; two channels, logic and multimeter 250 kS/s
//   Tier750   CH1 alone 750 kS/s; the rest 375 kS/s (the rates up to 0x0010)
//   Tier1000  CH1 alone 1 MS/s;   the rest 500 kS/s (beta)
enum class RateTier
{
    Tier500,
    Tier750,
    Tier1000
};

constexpr RateTier kDefaultRateTier = RateTier::Tier750;
constexpr int kRateTierCount = 3;

// Short label for menus and the status bar: "500 kSa/s", "750 kSa/s",
// "1 MSa/s (beta)".
const char* rateTierLabel(RateTier tier);

// The value stored under the "rate_tier" setting: "500", "750" or "1000".
const char* rateTierSettingValue(RateTier tier);

// The tier a stored setting names. Throws std::invalid_argument on any other
// value, so a corrupt settings line is reported, not guessed at.
RateTier rateTierFromSetting(const std::string& value);
