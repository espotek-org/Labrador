#include "app/RateTier.h"

#include <stdexcept>

const char* rateTierLabel(RateTier tier)
{
    switch (tier)
    {
    case RateTier::Tier500: return "500 kSa/s";
    case RateTier::Tier750: return "750 kSa/s";
    case RateTier::Tier1000: return "1 MSa/s (beta)";
    }
    throw std::logic_error("unknown rate tier");
}

const char* rateTierSettingValue(RateTier tier)
{
    switch (tier)
    {
    case RateTier::Tier500: return "500";
    case RateTier::Tier750: return "750";
    case RateTier::Tier1000: return "1000";
    }
    throw std::logic_error("unknown rate tier");
}

RateTier rateTierFromSetting(const std::string& value)
{
    if (value == "500")
        return RateTier::Tier500;
    if (value == "750")
        return RateTier::Tier750;
    if (value == "1000")
        return RateTier::Tier1000;
    throw std::invalid_argument("rate_tier setting must be 500, 750 or 1000, got '" + value + "'");
}
