#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace addon_config {

enum VehicleListStatsMask : uint32_t {
    kVehicleStatTopSpeed = 1u << 0,
    kVehicleStatAcceleration = 1u << 1,
    kVehicleStatPower = 1u << 2,
    kVehicleStatRolloutAcceleration = 1u << 3,
    kVehicleStatRolloutTopSpeed = 1u << 4,
    kVehicleStatRolloutControl = 1u << 5,
    kVehicleStatRolloutStrength = 1u << 6,
    kVehicleStatRolloutOffroad = 1u << 7,
    kVehicleStatRolloutDrift = 1u << 8,
    kVehicleStatRolloutNitrous = 1u << 9,
    kVehicleStatTier = 1u << 10,
    kVehicleStatPowerRpm = 1u << 11,
    kVehicleStatYear = 1u << 12
};

constexpr uint32_t kKnownVehicleListStatsMask =
    kVehicleStatTopSpeed | kVehicleStatAcceleration | kVehicleStatPower |
    kVehicleStatRolloutAcceleration | kVehicleStatRolloutTopSpeed |
    kVehicleStatRolloutControl | kVehicleStatRolloutStrength |
    kVehicleStatRolloutOffroad | kVehicleStatRolloutDrift |
    kVehicleStatRolloutNitrous | kVehicleStatTier |
    kVehicleStatPowerRpm | kVehicleStatYear;

struct VehicleListStats {
    float topSpeedMph = 0.0f;
    float accelerationSeconds = 0.0f;
    uint32_t powerHp = 0;
    float rolloutAcceleration = 0.0f;
    float rolloutTopSpeed = 0.0f;
    float rolloutControl = 0.0f;
    float rolloutStrength = 0.0f;
    float rolloutOffroad = 0.0f;
    float rolloutDrift = 0.0f;
    float rolloutNitrous = 0.0f;
    uint16_t tier = 0;
    uint16_t powerRpm = 0;
    uint16_t year = 0;
};

struct LocalizedTextLookupEntry {
    const wchar_t* text = nullptr;
};

struct AddonDefinition {
    uint32_t vehicleId = 0;
    uint32_t manufacturerId = 0;
    uint32_t donorVehicleId = 0;
    uint32_t vehicleNameStringId = 0;
    uint32_t vehicleDescriptionStringId = 0;
    uint32_t manufacturerNameStringId = 0;
    uint32_t vehicleListStatsMask = 0;
    VehicleListStats vehicleListStats{};
    std::string model;
    std::string description;
    std::string manufacturerName;
    std::wstring folder;
};

// Reads every immediate child folder of <game>\mods and loads addon.json files.
// Definitions and string IDs are sorted/assigned deterministically by vehicle ID.
bool LoadFromMods();
const std::vector<AddonDefinition>& Definitions();
// UTF-16 source strings retained for the native LocalisedText resolver override.
// This catalog is not displayed by the game until that resolver hook is connected.
const std::unordered_map<uint32_t, std::wstring>& LocalizedStrings();
// Returns a stable resolver-compatible record whose first field points to UTF-16 text.
const LocalizedTextLookupEntry* FindLocalizedTextLookupEntry(uint32_t stringId);

} // namespace addon_config
