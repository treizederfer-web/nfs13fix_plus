#include "addon_config.h"
#include "log.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace addon_config {
namespace {

constexpr uint32_t kFirstAddonStringId = 2366055;
constexpr uint32_t kSharedSwapCarStringId = 2366058;
constexpr uint32_t kMaximumAddonDefinitions = 256;
constexpr size_t kMaximumJsonBytes = 1024 * 1024;

std::vector<AddonDefinition>& DefinitionsStorage() {
    static std::vector<AddonDefinition> value;
    return value;
}
std::unordered_map<uint32_t, std::wstring>& LocalizedStringsStorage() {
    static std::unordered_map<uint32_t, std::wstring> value;
    return value;
}
std::map<uint32_t, LocalizedTextLookupEntry>& LocalizedLookupEntriesStorage() {
    static std::map<uint32_t, LocalizedTextLookupEntry> value;
    return value;
}

struct JsonValue {
    enum class Kind { Null, Boolean, Number, String, Object, Array } kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::unordered_map<std::string, JsonValue> object;
    std::vector<JsonValue> array;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& input) : input_(input) {}

    bool Parse(JsonValue& out) {
        SkipSpace();
        if (!ParseValue(out, 0))
            return false;
        SkipSpace();
        return position_ == input_.size();
    }

private:
    const std::string& input_;
    size_t position_ = 0;

    void SkipSpace() {
        while (position_ < input_.size()) {
            const char ch = input_[position_];
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
                break;
            ++position_;
        }
    }

    bool Consume(char ch) {
        SkipSpace();
        if (position_ >= input_.size() || input_[position_] != ch)
            return false;
        ++position_;
        return true;
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool ReadHex4(uint32_t& value) {
        if (position_ + 4 > input_.size())
            return false;
        value = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const char ch = input_[position_++];
            value <<= 4;
            if (ch >= '0' && ch <= '9')
                value |= static_cast<uint32_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f')
                value |= static_cast<uint32_t>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F')
                value |= static_cast<uint32_t>(ch - 'A' + 10);
            else
                return false;
        }
        return true;
    }

    bool ParseString(std::string& out) {
        if (!Consume('"'))
            return false;
        out.clear();
        while (position_ < input_.size()) {
            const unsigned char ch = static_cast<unsigned char>(input_[position_++]);
            if (ch == '"')
                return true;
            if (ch < 0x20)
                return false;
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                continue;
            }
            if (position_ >= input_.size())
                return false;
            const char escaped = input_[position_++];
            switch (escaped) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!ReadHex4(cp))
                    return false;
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    if (position_ + 2 > input_.size() ||
                        input_[position_] != '\\' || input_[position_ + 1] != 'u')
                        return false;
                    position_ += 2;
                    uint32_t low = 0;
                    if (!ReadHex4(low) || low < 0xDC00u || low > 0xDFFFu)
                        return false;
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    return false;
                }
                AppendUtf8(out, cp);
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        SkipSpace();
        const size_t start = position_;
        if (position_ < input_.size() && input_[position_] == '-')
            ++position_;
        if (position_ >= input_.size())
            return false;
        if (input_[position_] == '0') {
            ++position_;
        } else {
            if (input_[position_] < '1' || input_[position_] > '9')
                return false;
            while (position_ < input_.size() &&
                   input_[position_] >= '0' && input_[position_] <= '9')
                ++position_;
        }
        if (position_ < input_.size() && input_[position_] == '.') {
            ++position_;
            const size_t digits = position_;
            while (position_ < input_.size() &&
                   input_[position_] >= '0' && input_[position_] <= '9')
                ++position_;
            if (digits == position_)
                return false;
        }
        if (position_ < input_.size() &&
            (input_[position_] == 'e' || input_[position_] == 'E')) {
            ++position_;
            if (position_ < input_.size() &&
                (input_[position_] == '+' || input_[position_] == '-'))
                ++position_;
            const size_t digits = position_;
            while (position_ < input_.size() &&
                   input_[position_] >= '0' && input_[position_] <= '9')
                ++position_;
            if (digits == position_)
                return false;
        }
        const std::string token = input_.substr(start, position_ - start);
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (!end || *end || !std::isfinite(value))
            return false;
        out.kind = JsonValue::Kind::Number;
        out.number = value;
        return true;
    }

    bool ParseValue(JsonValue& out, unsigned depth) {
        if (depth > 32)
            return false;
        SkipSpace();
        if (position_ >= input_.size())
            return false;
        const char ch = input_[position_];
        if (ch == '"') {
            out.kind = JsonValue::Kind::String;
            return ParseString(out.string);
        }
        if (ch == '{') {
            ++position_;
            out.kind = JsonValue::Kind::Object;
            SkipSpace();
            if (Consume('}'))
                return true;
            for (;;) {
                std::string key;
                if (!ParseString(key) || !Consume(':'))
                    return false;
                JsonValue value;
                if (!ParseValue(value, depth + 1))
                    return false;
                if (!out.object.emplace(std::move(key), std::move(value)).second)
                    return false;
                SkipSpace();
                if (Consume('}'))
                    return true;
                if (!Consume(','))
                    return false;
            }
        }
        if (ch == '[') {
            ++position_;
            out.kind = JsonValue::Kind::Array;
            SkipSpace();
            if (Consume(']'))
                return true;
            for (;;) {
                JsonValue value;
                if (!ParseValue(value, depth + 1))
                    return false;
                out.array.push_back(std::move(value));
                SkipSpace();
                if (Consume(']'))
                    return true;
                if (!Consume(','))
                    return false;
            }
        }
        if (input_.compare(position_, 4, "true") == 0) {
            position_ += 4;
            out.kind = JsonValue::Kind::Boolean;
            out.boolean = true;
            return true;
        }
        if (input_.compare(position_, 5, "false") == 0) {
            position_ += 5;
            out.kind = JsonValue::Kind::Boolean;
            out.boolean = false;
            return true;
        }
        if (input_.compare(position_, 4, "null") == 0) {
            position_ += 4;
            out.kind = JsonValue::Kind::Null;
            return true;
        }
        return ParseNumber(out);
    }
};

const JsonValue* Field(const JsonValue& object, const char* name) {
    if (object.kind != JsonValue::Kind::Object)
        return nullptr;
    const auto it = object.object.find(name);
    return it == object.object.end() ? nullptr : &it->second;
}

bool StringField(const JsonValue& object, const char* name, std::string& value,
                 bool required = false) {
    const JsonValue* field = Field(object, name);
    if (!field)
        return !required;
    if (field->kind != JsonValue::Kind::String)
        return false;
    value = field->string;
    return !required || !value.empty();
}

bool NumberField(const JsonValue& object, const char* name, double& value,
                 bool& present) {
    const JsonValue* field = Field(object, name);
    present = field != nullptr;
    if (!field)
        return true;
    if (field->kind != JsonValue::Kind::Number || !std::isfinite(field->number))
        return false;
    value = field->number;
    return true;
}

bool UIntField(const JsonValue& object, const char* name, uint32_t& value,
               bool required = false) {
    double number = 0.0;
    bool present = false;
    if (!NumberField(object, name, number, present) || (!present && required) ||
        (present && (number < 0.0 || number > static_cast<double>(UINT32_MAX) ||
                     std::floor(number) != number)))
        return false;
    if (present)
        value = static_cast<uint32_t>(number);
    return true;
}

bool ReadUtf8File(const std::wstring& path, std::string& data) {
    // Read the exact addon.json path. NFS13Fix's ModLoader also aliases arbitrary
    // files by basename, so calling the hooked CreateFileW import could redirect
    // several different addon.json files to the same folder's definition.
    using CreateFileWFn = HANDLE (WINAPI*)(LPCWSTR, DWORD, DWORD,
                                           LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto openFile = kernel32
        ? reinterpret_cast<CreateFileWFn>(GetProcAddress(kernel32, "CreateFileW"))
        : nullptr;
    HANDLE file = openFile
        ? openFile(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
        : CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        size.QuadPart > static_cast<LONGLONG>(kMaximumJsonBytes)) {
        CloseHandle(file);
        return false;
    }
    data.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < data.size()) {
        DWORD read = 0;
        const DWORD request = static_cast<DWORD>(
            std::min<size_t>(data.size() - offset, 64 * 1024));
        if (!ReadFile(file, &data[offset], request, &read, nullptr) || !read) {
            CloseHandle(file);
            data.clear();
            return false;
        }
        offset += read;
    }
    CloseHandle(file);
    return true;
}

bool Utf8ToWide(const std::string& source, std::wstring& destination) {
    if (source.empty()) {
        destination.clear();
        return true;
    }
    if (source.size() > static_cast<size_t>(INT_MAX))
        return false;
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                           source.data(), static_cast<int>(source.size()),
                                           nullptr, 0);
    if (count <= 0)
        return false;
    destination.resize(static_cast<size_t>(count));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source.data(),
                               static_cast<int>(source.size()), destination.data(),
                               count) == count;
}

bool ParseDefinition(const std::string& json, const std::wstring& folder,
                     AddonDefinition& definition, std::string& error) {
    JsonValue root;
    JsonParser parser(json);
    if (!parser.Parse(root) || root.kind != JsonValue::Kind::Object) {
        error = "invalid JSON syntax or root object";
        return false;
    }

    uint32_t schemaVersion = 1;
    if (!UIntField(root, "schemaVersion", schemaVersion) || schemaVersion != 1) {
        error = "unsupported schemaVersion (expected 1)";
        return false;
    }
    if (!UIntField(root, "vehicleId", definition.vehicleId, true) ||
        !UIntField(root, "donorVehicleId", definition.donorVehicleId, true) ||
        !UIntField(root, "manufacturerId", definition.manufacturerId, true) ||
        !definition.vehicleId || definition.vehicleId >= INT32_MAX ||
        !definition.donorVehicleId || !definition.manufacturerId) {
        error = "vehicleId must be in [1, INT32_MAX-1] for EasyDrive's signed decimal child selector; donorVehicleId and manufacturerId must be positive integers";
        return false;
    }
    if (!StringField(root, "model", definition.model, true) ||
        !StringField(root, "description", definition.description) ||
        !StringField(root, "manufacturerName", definition.manufacturerName)) {
        error = "model, description and manufacturerName must be strings";
        return false;
    }
    if (definition.model.size() > 96 || definition.description.size() > 256 ||
        definition.manufacturerName.size() > 96) {
        error = "model/manufacturerName/description exceeds supported length";
        return false;
    }
    if (definition.model.find('\0') != std::string::npos ||
        definition.description.find('\0') != std::string::npos ||
        definition.manufacturerName.find('\0') != std::string::npos) {
        error = "model/manufacturerName/description contains an embedded NUL";
        return false;
    }
    std::wstring checkedText;
    if (!Utf8ToWide(definition.model, checkedText) ||
        !Utf8ToWide(definition.description, checkedText) ||
        !Utf8ToWide(definition.manufacturerName, checkedText)) {
        error = "model/manufacturerName/description is not valid UTF-8";
        return false;
    }
    definition.folder = folder;

    if (const JsonValue* year = Field(root, "year")) {
        if (year->kind != JsonValue::Kind::Number || year->number < 0 ||
            year->number > 65535 || std::floor(year->number) != year->number) {
            error = "year must be an integer between 0 and 65535";
            return false;
        }
        definition.vehicleListStats.year = static_cast<uint16_t>(year->number);
        if (definition.vehicleListStats.year)
            definition.vehicleListStatsMask |= kVehicleStatYear;
    }

    const JsonValue* display = Field(root, "displayStats");
    if (display && display->kind != JsonValue::Kind::Object) {
        error = "displayStats must be an object";
        return false;
    }
    if (display) {
        double value = 0.0;
        bool present = false;
        if (!NumberField(*display, "powerHp", value, present) ||
            (present && (value < 0.0 || value > 100000.0 || std::floor(value) != value))) {
            error = "displayStats.powerHp must be a non-negative integer";
            return false;
        }
        if (present) {
            definition.vehicleListStats.powerHp = static_cast<uint32_t>(value);
            definition.vehicleListStatsMask |= kVehicleStatPower;
        }

        if (!NumberField(*display, "topSpeedKmh", value, present) ||
            (present && (value <= 0.0 || value > 2000.0))) {
            error = "displayStats.topSpeedKmh must be between 0 and 2000";
            return false;
        }
        if (present) {
            definition.vehicleListStats.topSpeedMph =
                static_cast<float>(value * 0.621371192237334);
            definition.vehicleListStatsMask |= kVehicleStatTopSpeed;
        }

        if (!NumberField(*display, "acceleration0to100", value, present) ||
            (present && (value <= 0.0 || value > 120.0))) {
            error = "displayStats.acceleration0to100 must be between 0 and 120 seconds";
            return false;
        }
        if (present) {
            // The game's VehicleList field is a single acceleration-time value.
            // Keep the 0-100 km/h input as supplied presentation metadata; it is
            // not a physics change and is not converted into a true 0-60 mph time.
            definition.vehicleListStats.accelerationSeconds = static_cast<float>(value);
            definition.vehicleListStatsMask |= kVehicleStatAcceleration;
        }

        const JsonValue* rollout = Field(*display, "rollout");
        if (rollout && rollout->kind != JsonValue::Kind::Object) {
            error = "displayStats.rollout must be an object";
            return false;
        }
        if (rollout) {
            struct RolloutField {
                const char* name;
                uint32_t bit;
                float VehicleListStats::*member;
            };
            const RolloutField fields[] = {
                {"acceleration", kVehicleStatRolloutAcceleration, &VehicleListStats::rolloutAcceleration},
                {"topSpeed", kVehicleStatRolloutTopSpeed, &VehicleListStats::rolloutTopSpeed},
                {"control", kVehicleStatRolloutControl, &VehicleListStats::rolloutControl},
                {"strength", kVehicleStatRolloutStrength, &VehicleListStats::rolloutStrength},
                {"offroad", kVehicleStatRolloutOffroad, &VehicleListStats::rolloutOffroad},
                {"drift", kVehicleStatRolloutDrift, &VehicleListStats::rolloutDrift},
                {"nitrous", kVehicleStatRolloutNitrous, &VehicleListStats::rolloutNitrous}
            };
            for (const RolloutField& field : fields) {
                if (!NumberField(*rollout, field.name, value, present) ||
                    (present && (value < 0.0 || value > 10.0))) {
                    error = std::string("displayStats.rollout.") + field.name +
                            " must be between 0 and 10";
                    return false;
                }
                if (present) {
                    definition.vehicleListStats.*(field.member) = static_cast<float>(value);
                    definition.vehicleListStatsMask |= field.bit;
                }
            }
        }
    }
    return true;
}

void RegisterString(uint32_t id, const std::string& utf8) {
    std::wstring wide;
    if (!Utf8ToWide(utf8, wide))
        return;

    const auto inserted = LocalizedStringsStorage().emplace(id, std::move(wide));
    if (inserted.second) {
        // The resolver's native return value is a pointer to a record whose
        // first field is a UTF-16 text pointer. Keep a separate stable record
        // in std::map so the game can retain its address across UI operations.
        LocalizedLookupEntriesStorage().emplace(
            id, LocalizedTextLookupEntry{inserted.first->second.c_str()});
    }
}

uint32_t NextStringId(uint32_t& next) {
    if (next == kSharedSwapCarStringId)
        ++next;
    return next++;
}

} // namespace

bool LoadFromMods() {
    DefinitionsStorage().clear();
    LocalizedStringsStorage().clear();
    LocalizedLookupEntriesStorage().clear();

    wchar_t executable[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, executable, MAX_PATH))
        return false;
    std::wstring gameDirectory(executable);
    const size_t slash = gameDirectory.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    gameDirectory.resize(slash);
    const std::wstring modsDirectory = gameDirectory + L"\\mods";

    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW((modsDirectory + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) {
        // A missing mods directory is a valid no-ADDON configuration.
        return true;
    }

    bool valid = true;
    do {
        const std::wstring folderName = entry.cFileName;
        if (folderName == L"." || folderName == L".." ||
            !(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            continue;

        const std::wstring folder = modsDirectory + L"\\" + folderName;
        const std::wstring jsonPath = folder + L"\\addon.json";
        if (GetFileAttributesW(jsonPath.c_str()) == INVALID_FILE_ATTRIBUTES)
            continue;

        std::string json;
        AddonDefinition definition;
        std::string error;
        bool definitionValid = true;
        if (!ReadUtf8File(jsonPath, json)) {
            error = "could not read addon.json (missing, empty, or larger than 1 MiB)";
            definitionValid = false;
        } else if (!ParseDefinition(json, folder, definition, error)) {
            definitionValid = false;
        }
        if (!definitionValid) {
            LOGF("[addon][json] invalid %ls\\addon.json: %s",
                 folderName.c_str(), error.c_str());
            valid = false;
            continue;
        }
        DefinitionsStorage().push_back(std::move(definition));
    } while (FindNextFileW(search, &entry));
    FindClose(search);

    if (!valid) {
        DefinitionsStorage().clear();
        return false;
    }

    std::sort(DefinitionsStorage().begin(), DefinitionsStorage().end(),
              [](const AddonDefinition& a, const AddonDefinition& b) {
                  return a.vehicleId < b.vehicleId;
              });
    if (DefinitionsStorage().size() > kMaximumAddonDefinitions) {
        LOGF("[addon][json] too many ADDON definitions: %zu (maximum %u)",
             DefinitionsStorage().size(), kMaximumAddonDefinitions);
        DefinitionsStorage().clear();
        return false;
    }

    std::unordered_set<uint32_t> vehicleIds;
    std::map<uint32_t, std::pair<std::string, uint32_t>> customMakers;
    for (const AddonDefinition& definition : DefinitionsStorage()) {
        if (!vehicleIds.insert(definition.vehicleId).second) {
            LOGF("[addon][json] duplicate vehicleId=%u", definition.vehicleId);
            DefinitionsStorage().clear();
            return false;
        }
        if (definition.manufacturerName.empty())
            continue;
        const auto found = customMakers.find(definition.manufacturerId);
        if (found != customMakers.end() &&
            found->second.first != definition.manufacturerName) {
            LOGF("[addon][json] manufacturerId=%08X has conflicting names",
                 definition.manufacturerId);
            DefinitionsStorage().clear();
            return false;
        }
        customMakers.emplace(definition.manufacturerId,
            std::make_pair(definition.manufacturerName, 0u));
    }

    uint32_t nextStringId = kFirstAddonStringId;
    for (auto& maker : customMakers) {
        maker.second.second = NextStringId(nextStringId);
        RegisterString(maker.second.second, maker.second.first);
    }
    for (AddonDefinition& definition : DefinitionsStorage()) {
        const auto maker = customMakers.find(definition.manufacturerId);
        if (maker != customMakers.end())
            definition.manufacturerNameStringId = maker->second.second;
        definition.vehicleNameStringId = NextStringId(nextStringId);
        definition.vehicleDescriptionStringId = NextStringId(nextStringId);
        RegisterString(definition.vehicleNameStringId, definition.model);
        RegisterString(definition.vehicleDescriptionStringId,
                       definition.description.empty() ? definition.model : definition.description);
    }

    LOGF("[addon][json] loaded %zu ADDON definition(s); prepared %zu localized string override(s) in memory",
         DefinitionsStorage().size(), LocalizedStringsStorage().size());
    for (const AddonDefinition& definition : DefinitionsStorage()) {
        LOGF("[addon][json] vehicle=%u donor=%u manufacturer=%08X model=%s year=%u statsMask=%08X folder=%ls",
             definition.vehicleId, definition.donorVehicleId, definition.manufacturerId,
             definition.model.c_str(), definition.vehicleListStats.year,
             definition.vehicleListStatsMask, definition.folder.c_str());
    }
    return true;
}

const std::vector<AddonDefinition>& Definitions() {
    return DefinitionsStorage();
}

const std::unordered_map<uint32_t, std::wstring>& LocalizedStrings() {
    return LocalizedStringsStorage();
}

const LocalizedTextLookupEntry* FindLocalizedTextLookupEntry(uint32_t stringId) {
    const auto it = LocalizedLookupEntriesStorage().find(stringId);
    return it == LocalizedLookupEntriesStorage().end() ? nullptr : &it->second;
}

} // namespace addon_config
