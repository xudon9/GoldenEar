#include "audio.hpp"
#include "i18n.hpp"
#include "encoded_audio_cache.hpp"
#include "hearing_session.hpp"
#include "resource.h"

#include <commdlg.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <future>
#include <iomanip>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace {

constexpr int width = 1180;
constexpr int height = 740;
constexpr long long seekStepSeconds = 5;

struct Palette {
    COLORREF background, surface, raised, hovered, line;
    COLORREF textColor, muted, disabled, accent, successColor, errorColor;
    COLORREF primary, primaryHover, primaryText;
    COLORREF selected, selectedHover, selectedBorder, selectedText;
    COLORREF waveform, clipWaveform;
};

constexpr Palette lightColors {
    RGB(243, 243, 243), RGB(253, 253, 253), RGB(248, 248, 248), RGB(235, 235, 235), RGB(208, 208, 208),
    RGB(26, 26, 26), RGB(82, 82, 82), RGB(113, 113, 113), RGB(0, 90, 158), RGB(16, 112, 61), RGB(161, 38, 26),
    RGB(0, 103, 192), RGB(0, 86, 160), RGB(255, 255, 255),
    RGB(229, 241, 251), RGB(217, 234, 248), RGB(97, 149, 189), RGB(0, 76, 135),
    RGB(109, 109, 109), RGB(59, 115, 158)
};

constexpr Palette darkColors {
    RGB(32, 32, 32), RGB(39, 39, 39), RGB(48, 48, 48), RGB(60, 60, 60), RGB(80, 80, 80),
    RGB(246, 246, 246), RGB(187, 187, 187), RGB(139, 139, 139), RGB(153, 215, 255), RGB(128, 222, 153), RGB(255, 177, 158),
    RGB(153, 215, 255), RGB(177, 225, 255), RGB(0, 42, 69),
    RGB(27, 58, 81), RGB(34, 71, 98), RGB(113, 167, 206), RGB(173, 222, 255),
    RGB(140, 140, 140), RGB(117, 177, 218)
};

Palette contrastColors() {
    const auto window = GetSysColor(COLOR_WINDOW);
    const auto text = GetSysColor(COLOR_WINDOWTEXT);
    const auto face = GetSysColor(COLOR_BTNFACE);
    const auto highlight = GetSysColor(COLOR_HIGHLIGHT);
    const auto highlightedText = GetSysColor(COLOR_HIGHLIGHTTEXT);
    return {window, window, face, face, GetSysColor(COLOR_BTNTEXT),
            text, text, GetSysColor(COLOR_GRAYTEXT), text, text, text,
            highlight, highlight, highlightedText,
            highlight, highlight, text, highlightedText, text, highlightedText};
}

DWORD windowsPersonalization(const wchar_t* setting, DWORD fallback) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     setting, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) return value;
    return fallback;
}

COLORREF blendColor(COLORREF foreground, COLORREF background, int foregroundPercent) {
    const auto mix = [foregroundPercent](BYTE front, BYTE back) {
        return static_cast<BYTE>((static_cast<int>(front) * foregroundPercent + static_cast<int>(back) * (100 - foregroundPercent)) / 100);
    };
    return RGB(mix(GetRValue(foreground), GetRValue(background)),
               mix(GetGValue(foreground), GetGValue(background)),
               mix(GetBValue(foreground), GetBValue(background)));
}

COLORREF readableTextColor(COLORREF background) {
    const auto brightness = 299 * GetRValue(background) + 587 * GetGValue(background) + 114 * GetBValue(background);
    return brightness >= 150000 ? RGB(20, 20, 20) : RGB(255, 255, 255);
}

constexpr RECT rect(int x, int y, int w, int h) { return {x, y, x + w, y + h}; }
constexpr auto panelArea = rect(39, 110, 705, 574);
constexpr int secondaryPanelOffset = (width - panelArea.left - panelArea.right) / 2;

constexpr std::size_t bytesPerMiB = 1024 * 1024;
constexpr std::size_t maxCacheLimitMiB = std::numeric_limits<std::size_t>::max() / bytesPerMiB;

template <class Char>
std::optional<std::size_t> parseCacheLimit(std::basic_string_view<Char> text) {
    if (text.empty()) return {};
    std::size_t value = 0;
    for (const auto ch : text) {
        if (ch < '0' || ch > '9') return {};
        const auto digit = static_cast<std::size_t>(ch - '0');
        if (value > (maxCacheLimitMiB - digit) / 10) return {};
        value = value * 10 + digit;
    }
    return value;
}

constexpr std::uint32_t dibRgb(unsigned red, unsigned green, unsigned blue) {
    return (red << 16) | (green << 8) | blue;
}

void tintBackdropPixels(std::span<std::uint32_t> pixels, std::uint32_t base, COLORREF background, unsigned opacity) {
    const auto tint = (opacity << 24) | dibRgb(GetRValue(background) * opacity / 255,
                                              GetGValue(background) * opacity / 255,
                                              GetBValue(background) * opacity / 255);
    // Keep GDI content opaque and show Acrylic through the untouched background.
    for (auto& pixel : pixels) {
        pixel = pixel == base ? tint : pixel | 0xff000000U;
    }
}

enum class WaveformControl { None, ZoomIn, ZoomOut, WholeTrack, Plot, Scrollbar };

struct WaveformLayout {
    static constexpr RECT zoomIn = rect(16, 12, 38, 34);
    static constexpr RECT zoomOut = rect(60, 12, 38, 34);
    static constexpr RECT wholeTrack = rect(110, 12, 124, 34);
    static constexpr int laneGap = 8;
    static constexpr int plotInset = 10;
    RECT plot;
    RECT scrollbar;

    explicit WaveformLayout(HWND window) {
        RECT client {};
        GetClientRect(window, &client);
        const int right = std::max(37L, client.right - 16);
        plot = {16, 56, right, std::max(114L, client.bottom - 32)};
        scrollbar = {16, plot.bottom + 6, right, plot.bottom + 24};
    }

    int plotWidth() const { return plot.right - plot.left - 2 * plotInset; }
    int scrollWidth() const { return scrollbar.right - scrollbar.left; }

    WaveformControl controlAt(POINT point) const {
        if (PtInRect(&zoomIn, point)) return WaveformControl::ZoomIn;
        if (PtInRect(&zoomOut, point)) return WaveformControl::ZoomOut;
        if (PtInRect(&wholeTrack, point)) return WaveformControl::WholeTrack;
        if (PtInRect(&plot, point)) return WaveformControl::Plot;
        if (PtInRect(&scrollbar, point)) return WaveformControl::Scrollbar;
        return WaveformControl::None;
    }
};

enum Shortcut { HearA, HearB, HearX, ToggleAB, Play, Back, Forward, AnswerA, AnswerB, KeyCount };
constexpr std::array<int, KeyCount> defaultKeys {'J', 'K', 'L', VK_OEM_1, VK_SPACE, VK_OEM_COMMA, VK_OEM_PERIOD, 'U', 'I'};
constexpr std::array<int, maxHearingBeeps + 1> hearingAnswerKeys {'0', '1', '2', '3'};
constexpr std::array<Text, KeyCount> shortcutNames {
    Text::ListenA, Text::ListenB, Text::ListenX, Text::ToggleAB, Text::PlayPause,
    Text::SeekBack, Text::SeekForward, Text::AnswerA, Text::AnswerB
};
constexpr std::array modeNames {Text::Abx, Text::Identify, Text::HearingRange};

enum Control {
    Home = 1, Library, Preferences, Import, Start, Finish, Skip, ChooseTrack, Next, Retry, Seek,
    PlayPause, Rewind, FastForward, SelectA, SelectB, SelectX, Toggle, SubmitA, SubmitB,
    PreviousPage, NextPage, ResetKeys, ToggleBundled, MarkLoop, ClearLoop, NextAndPlay, TogglePractice, ToggleAdvancedSetup,
    PreferenceBase = 30, ModeBase = 40, DifficultyBase = 50, CodecPicker = 60, KeyBase = 70,
    ThemeBase = 80, LanguageBase = 90, RemoveBase = 100,
    RestartOnFinishOption = 110, ShuffleTracksOption, BackToSetup, ClearEncodedAudioCache, RandomTrack, PickTrackBase = 120,
    ProfileBase = 140, LadderTrialCount = 170, AccentColorButton, ResetAccentColor, OpenWaveforms,
    CacheLimitEdit, ApplyCacheLimit, HearingReference, HearingPlay, HearingZero, HearingOne, HearingTwo, HearingThree, HearingNext,
    HearingLadderTrialCount, OpenProject, OpenReleases, OpenTrackCredits, ChooseFfmpeg, ResetFfmpeg,
    HearingFrequencyBase = 190
};

enum class Panel { Main, Library, Preferences };
enum class PreferencePage { Appearance, Language, Shortcuts, Session, Audio, About };
constexpr std::array preferencePages {Text::Appearance, Text::Language, Text::Shortcuts, Text::SessionOptions,
    Text::AudioSettings, Text::About};
constexpr std::array<std::wstring_view, codecs.size()> codecNames {L"MP3", L"AAC", L"LDAC", L"aptX HD", L"SBC"};
constexpr std::array scenarioNames {Text::AacEveryday, Text::AacHigherRate, Text::LdacMetro, Text::LdacCafe,
    Text::LdacStudy, Text::AptxHome, Text::SbcBasic, Text::SbcHigh};

std::wstring_view codecName(Codec codec) { return codecNames[static_cast<std::size_t>(codec)]; }
enum class ThemeSetting { System, Light, Dark };
enum class Font { Small, Body, Bold, Title, Hero, Sample, Mono, Chinese, Icon, Count };
using FontSet = std::array<HFONT, static_cast<std::size_t>(Font::Count)>;
enum class Style { Normal, Primary, Selected, Quiet, Flat };
enum class TransportIcon { Play, Pause, Rewind, FastForward };
// These glyphs are shared by Segoe Fluent Icons and Segoe MDL2 Assets.
enum class ActionIcon : wchar_t {
    Settings = L'\uE713', Library = L'\uE90B', Import = L'\uE8B5', Play = L'\uE768', Next = L'\uE72A', Back = L'\uE72B',
    Delete = L'\uE74D', Shuffle = L'\uE8B1', Home = L'\uE80F', OpenLink = L'\uE8A7'
};
enum class ControlRole { Action, Checkbox, Radio };

struct Hit {
    int id;
    RECT area;
    ControlRole role = ControlRole::Action;
    bool checked = false;
    int group = 0;
};

struct NumberInput {
    HWND edit = nullptr;
    HWND spinner = nullptr;
};

class CommonControlsTheme {
public:
    explicit CommonControlsTheme(HINSTANCE instance) {
        ACTCTXW manifest {};
        manifest.cbSize = sizeof(manifest);
        manifest.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
        manifest.hModule = instance;
        manifest.lpResourceName = MAKEINTRESOURCEW(IDR_CONTROLS_MANIFEST);
        context = CreateActCtxW(&manifest);
        if (context != INVALID_HANDLE_VALUE) active = ActivateActCtx(context, &cookie) != FALSE;
    }

    ~CommonControlsTheme() {
        if (active) DeactivateActCtx(0, cookie);
        if (context != INVALID_HANDLE_VALUE) ReleaseActCtx(context);
    }

    CommonControlsTheme(const CommonControlsTheme&) = delete;
    CommonControlsTheme& operator=(const CommonControlsTheme&) = delete;

private:
    HANDLE context = INVALID_HANDLE_VALUE;
    ULONG_PTR cookie = 0;
    bool active = false;
};

HFONT createIconFont(const wchar_t* family) {
    const auto dc = CreateCompatibleDC(nullptr);
    if (!dc) return nullptr;
    const auto font = CreateFontW(-18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, family);
    wchar_t actualFamily[LF_FACESIZE] {};
    const bool available = font && SelectObject(dc, font) &&
        GetTextFaceW(dc, static_cast<int>(std::size(actualFamily)), actualFamily) && lstrcmpiW(family, actualFamily) == 0;
    DeleteDC(dc);
    if (available) return font;
    if (font) DeleteObject(font);
    return nullptr;
}

std::wstring keyName(int key, const Localizer& locale) {
    if (key == VK_SPACE) return std::wstring(locale.get(Text::SpaceKey));
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::wstring(1, static_cast<wchar_t>(key));
    const UINT character = MapVirtualKeyW(key, MAPVK_VK_TO_CHAR) & 0xffff;
    if (character >= L' ' && character != 127 && key != VK_DELETE) return std::wstring(1, static_cast<wchar_t>(character));
    wchar_t name[40] {};
    const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    const LONG packed = static_cast<LONG>((scan & 0xff) << 16) | ((scan & 0xff00) ? (1 << 24) : 0);
    if (GetKeyNameTextW(packed, name, static_cast<int>(std::size(name)))) return name;
    return locale.format(Text::KeyCode, key);
}

bool bindable(int key) {
    switch (key) {
    case VK_TAB: case VK_RETURN: case VK_ESCAPE:
    case VK_SHIFT: case VK_CONTROL: case VK_MENU:
    case VK_LWIN: case VK_RWIN: case VK_APPS:
        return false;
    default:
        return key >= VK_BACK && key <= 254 && MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX) != 0;
    }
}

wchar_t sideName(int side) { return L"ABX"[side]; }

std::wstring clockText(std::size_t frames, int rate, bool precise = false) {
    const auto seconds = frames / rate;
    auto label = std::to_wstring(seconds / 60) + L":" + (seconds % 60 < 10 ? L"0" : L"") + std::to_wstring(seconds % 60);
    if (precise) {
        const auto hundredths = frames % rate * 100 / rate;
        label.append(hundredths < 10 ? L".0" : L".").append(std::to_wstring(hundredths));
    }
    return label;
}

std::wstring percent(unsigned hits, unsigned total) {
    return std::to_wstring(static_cast<unsigned>(std::lround(100.0 * hits / total))) + L"%";
}

Text audioMessage(AudioIssue issue) {
    switch (issue) {
    case AudioIssue::Cancelled: return Text::AudioCancelled;
    case AudioIssue::PipeCreate: return Text::AudioPipeCreate;
    case AudioIssue::PipeConfigure: return Text::AudioPipeConfigure;
    case AudioIssue::FileHandles: return Text::AudioFileHandles;
    case AudioIssue::FfmpegUnavailable: return Text::FfmpegUnavailable;
    case AudioIssue::FfmpegLaunchFailed: return Text::FfmpegLaunchFailed;
    case AudioIssue::FfmpegFailed: return Text::FfmpegFailed;
    case AudioIssue::LdacFailed: return Text::LdacFailed;
    case AudioIssue::Incomplete: return Text::IncompleteAudio;
    case AudioIssue::TrackMissing: return Text::TrackMissing;
    case AudioIssue::TrackTooLong: return Text::TrackTooLong;
    case AudioIssue::Empty: return Text::NoAudio;
    case AudioIssue::Memory: return Text::AudioMemory;
    case AudioIssue::Io: return Text::AudioIo;
    case AudioIssue::OutputUnavailable: return Text::OutputUnavailable;
    case AudioIssue::OutputStopped: return Text::OutputStopped;
    case AudioIssue::None: return Text::UnexpectedError;
    }
    return Text::UnexpectedError;
}

struct BundledTrack {
    fs::path path;
    std::wstring_view title;
    std::wstring_view performer;
};

std::vector<BundledTrack> loadBundledTracks() {
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) return {};
    executable.resize(length);
    const auto directory = fs::path(executable).parent_path() / L"tracks";

    std::vector<BundledTrack> tracks;
    const auto add = [&](const wchar_t* filename, std::wstring_view title, std::wstring_view performer) {
        auto path = directory / filename;
        std::error_code error;
        if (fs::is_regular_file(path, error)) tracks.push_back({std::move(path), title, performer});
    };
    add(L"goldberg-aria.flac", L"Bach — Goldberg Variations, Aria", L"Kimiko Ishizaka");
    add(L"goldberg-variatio-1.flac", L"Bach — Goldberg Variations, Variation 1", L"Kimiko Ishizaka");
    add(L"beethoven-op18-6-i.flac", L"Beethoven — String Quartet No. 6, I", L"Musopen String Quartet");
    return tracks;
}

struct Settings {
    static constexpr auto currentVersion = "GoldenEar15";

    std::vector<fs::path> tracks;
    std::array<int, KeyCount> keys = defaultKeys;
    Mode mode = Mode::Abx;
    Difficulty difficulty = Difficulty::Ladder;
    unsigned trialsPerLevel = Session::defaultTrialsPerLevel;
    std::size_t cacheLimitMiB = EncodedAudioCache::defaultByteLimit / bytesPerMiB;
    Codec codec = Codec::Mp3;
    unsigned enabled = (1U << profiles.size()) - 1;
    unsigned hearingEnabled = defaultHearingFrequencies;
    Difficulty hearingDifficulty = Difficulty::Ladder;
    unsigned hearingTrialsPerFrequency = HearingSession::defaultTrialsPerFrequency;
    LanguageSetting language = LanguageSetting::Auto;
    ThemeSetting theme = ThemeSetting::System;
    std::optional<COLORREF> accentColor;
    bool includeBundled = true;
    bool practice = false;
    bool restartOnFinish = true;
    bool shuffleTracks = Session::defaultShuffleTracks;
    fs::path ffmpeg;
    fs::path file;

    void load() {
        if (const DWORD length = GetEnvironmentVariableW(L"GOLDEN_EAR_HOME", nullptr, 0); length) {
            std::wstring directory(length, L'\0');
            const DWORD copied = GetEnvironmentVariableW(L"GOLDEN_EAR_HOME", directory.data(), length);
            if (copied && copied < length) file = fs::path(directory.substr(0, copied)) / L"settings.txt";
        }
        if (file.empty()) {
            PWSTR local = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
                file = fs::path(local) / L"GoldenEar" / L"settings.txt";
            }
            CoTaskMemFree(local);
        }
        if (file.empty()) return;
        std::ifstream in(file);
        std::string version;
        if (!(in >> version)) return;
        const bool hasFfmpegPath = version == currentVersion;
        const bool hasHearingTrialCount = hasFfmpegPath || version == "GoldenEar14";
        const bool hasHearingDifficulty = hasHearingTrialCount || version == "GoldenEar13";
        const bool hasHearingRange = hasHearingDifficulty || version == "GoldenEar12";
        const bool hasCacheLimit = hasHearingRange || version == "GoldenEar11";
        const bool hasNewShortcutDefaults = hasCacheLimit || version == "GoldenEar10";
        const bool hasAccent = hasNewShortcutDefaults || version == "GoldenEar9";
        const bool hasTrialsPerLevel = hasAccent || version == "GoldenEar8";
        const bool hasCodecs = hasTrialsPerLevel || version == "GoldenEar7";
        const bool hasSessionOptions = hasCodecs || version == "GoldenEar6";
        const bool hasPractice = hasSessionOptions || version == "GoldenEar5";
        const bool hasTheme = hasPractice || version == "GoldenEar4";
        if (!hasTheme && version != "GoldenEar3" && version != "GoldenEar2" && version != "GoldenEar1") return;
        int savedMode = 0;
        int savedDifficulty = 0;
        unsigned savedEnabled = 0;
        if (!(in >> savedMode >> savedDifficulty >> savedEnabled)) return;
        if (savedMode == 1 || savedMode == 2) mode = Mode::Identify; // Saved Preference mode becomes Identify Hi-Fi.
        if (hasHearingRange && savedMode == static_cast<int>(Mode::HearingRange)) mode = Mode::HearingRange;
        if (savedDifficulty >= 0 && savedDifficulty <= 1) difficulty = static_cast<Difficulty>(savedDifficulty);
        for (const Codec candidate : codecs) {
            if (!hasCodecs && candidate != Codec::Mp3) break;
            const unsigned mask = profileMask(candidate);
            if (savedEnabled & mask) enabled = (enabled & ~mask) | (savedEnabled & mask);
        }
        if (version != "GoldenEar1") {
            std::string code;
            if (!(in >> code)) return;
            language = parseLanguageCode(code);
        }
        if (hasTheme || version == "GoldenEar3") {
            int savedIncludeBundled = 1;
            if (!(in >> savedIncludeBundled)) return;
            includeBundled = savedIncludeBundled != 0;
        }
        if (hasTheme) {
            int savedTheme = 0;
            if (!(in >> savedTheme)) return;
            if (savedTheme >= 0 && savedTheme <= static_cast<int>(ThemeSetting::Dark)) theme = static_cast<ThemeSetting>(savedTheme);
        }
        if (hasAccent) {
            int savedAccent = 0;
            unsigned savedAccentColor = 0;
            if (!(in >> savedAccent >> savedAccentColor)) return;
            if (savedAccent != 0) accentColor = static_cast<COLORREF>(savedAccentColor);
        }
        if (hasPractice && !(in >> practice)) return;
        if (hasSessionOptions && !(in >> restartOnFinish >> shuffleTracks)) return;
        if (hasCodecs) {
            int savedCodec = 0;
            if (!(in >> savedCodec)) return;
            if (savedCodec >= 0 && savedCodec < static_cast<int>(codecs.size())) codec = codecs[savedCodec];
        }
        if (hasTrialsPerLevel) {
            unsigned savedTrialsPerLevel = 0;
            if (!(in >> savedTrialsPerLevel)) return;
            if (savedTrialsPerLevel > 0 && savedTrialsPerLevel <= Session::maxTrialsPerLevel) {
                trialsPerLevel = savedTrialsPerLevel;
            }
        }
        if (hasCacheLimit) {
            std::string savedLimit;
            if (!(in >> savedLimit)) return;
            if (const auto limit = parseCacheLimit(std::string_view(savedLimit))) cacheLimitMiB = *limit;
        }
        if (hasHearingRange) {
            unsigned savedFrequencies = 0;
            if (!(in >> savedFrequencies)) return;
            if (savedFrequencies & hearingFrequencyMask) hearingEnabled = savedFrequencies & hearingFrequencyMask;
        }
        if (hasHearingDifficulty) {
            int savedHearingDifficulty = 0;
            if (!(in >> savedHearingDifficulty)) return;
            if (savedHearingDifficulty >= 0 && savedHearingDifficulty <= 1) {
                hearingDifficulty = static_cast<Difficulty>(savedHearingDifficulty);
            }
        }
        if (hasHearingTrialCount) {
            unsigned savedCount = 0;
            if (!(in >> savedCount)) return;
            if (savedCount > 0 && savedCount <= HearingSession::maxTrialsPerFrequency) hearingTrialsPerFrequency = savedCount;
        }
        auto savedKeys = keys;
        std::vector<int> read;
        for (auto& key : savedKeys) {
            if (!(in >> key)) return;
            if (bindable(key) && std::find(read.begin(), read.end(), key) == read.end()) read.push_back(key);
        }
        // Migrate the old stock layout as a unit so custom bindings keep their assignments.
        auto legacyDefaults = defaultKeys;
        legacyDefaults[AnswerA] = '1';
        legacyDefaults[AnswerB] = '2';
        if (read.size() == keys.size() && (hasNewShortcutDefaults || savedKeys != legacyDefaults)) keys = savedKeys;
        if (hasFfmpegPath) {
            std::string path;
            if (!(in >> std::quoted(path))) return;
            try {
                fs::path executable(std::u8string(path.begin(), path.end()));
                if (executable.is_absolute()) ffmpeg = std::move(executable);
            } catch (const fs::filesystem_error&) {
                // A malformed FFmpeg path falls back to automatic discovery.
            }
        }
        for (std::string path; in >> std::quoted(path);) {
            try {
                tracks.emplace_back(std::u8string(path.begin(), path.end()));
            } catch (const fs::filesystem_error&) {
                // A malformed path should not prevent the rest of the library from loading.
            }
        }
    }

    bool save() const {
        if (file.empty()) return false;
        std::error_code error;
        fs::create_directories(file.parent_path(), error);
        if (error) return false;
        auto temp = file;
        temp += L".new";
        std::ofstream out(temp, std::ios::trunc);
        out << currentVersion << '\n' << static_cast<int>(mode) << ' ' << static_cast<int>(difficulty) << ' ' << enabled
            << ' ' << languageCode(language) << ' ' << includeBundled << ' ' << static_cast<int>(theme)
            << ' ' << (accentColor ? 1 : 0) << ' ' << static_cast<unsigned>(accentColor.value_or(0)) << ' ' << practice
            << ' ' << restartOnFinish << ' ' << shuffleTracks << ' ' << static_cast<int>(codec) << ' ' << trialsPerLevel
            << ' ' << cacheLimitMiB << ' ' << hearingEnabled << ' ' << static_cast<int>(hearingDifficulty)
            << ' ' << hearingTrialsPerFrequency << '\n';
        for (int key : keys) out << key << ' ';
        out << '\n';
        const auto ffmpegUtf8 = ffmpeg.u8string();
        out << std::quoted(std::string(ffmpegUtf8.begin(), ffmpegUtf8.end())) << '\n';
        for (const auto& path : tracks) {
            const auto utf8 = path.u8string();
            out << std::quoted(std::string(utf8.begin(), utf8.end())) << '\n';
        }
        out.close();
        return out.good() && MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
};

struct Layout {
    int x;
    int y;
    int w;
    int h;

    static Layout forWindow(HWND window) {
        RECT area {};
        GetClientRect(window, &area);
        const double scale = std::min(static_cast<double>(area.right) / width, static_cast<double>(area.bottom) / height);
        const int w = std::max(1, static_cast<int>(width * scale));
        const int h = std::max(1, static_cast<int>(height * scale));
        return {(area.right - w) / 2, (area.bottom - h) / 2, w, h};
    }

    POINT point(int px, int py) const {
        return {static_cast<LONG>((px - x) * static_cast<double>(width) / w),
                static_cast<LONG>((py - y) * static_cast<double>(height) / h)};
    }
};

RECT startupWindowBounds(DWORD style) {
    POINT cursor {};
    GetCursorPos(&cursor);
    MONITORINFO monitor {};
    monitor.cbSize = sizeof(monitor);
    RECT workArea {};
    if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
        workArea = monitor.rcWork;
    } else if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
        workArea = rect(0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    }

    RECT frame {};
    AdjustWindowRectEx(&frame, style, FALSE, 0);
    const int frameWidth = frame.right - frame.left;
    const int frameHeight = frame.bottom - frame.top;
    const auto screen = GetDC(nullptr);
    const int dpi = screen ? std::max(96, GetDeviceCaps(screen, LOGPIXELSX)) : 96;
    if (screen) ReleaseDC(nullptr, screen);

    const int workWidth = workArea.right - workArea.left;
    const int workHeight = workArea.bottom - workArea.top;
    const int margin = MulDiv(24, dpi, 96);
    constexpr int preferredClientWidth = 1200;
    const double scale = std::min({static_cast<double>(MulDiv(preferredClientWidth, dpi, 96)) / width,
        std::max(1, workWidth - frameWidth - margin) / static_cast<double>(width),
        std::max(1, workHeight - frameHeight - margin) / static_cast<double>(height)});
    const int outerWidth = std::max(1, static_cast<int>(width * scale)) + frameWidth;
    const int outerHeight = std::max(1, static_cast<int>(height * scale)) + frameHeight;
    return rect(workArea.left + (workWidth - outerWidth) / 2,
                workArea.top + (workHeight - outerHeight) / 2, outerWidth, outerHeight);
}

bool setAcrylicBackdrop(HWND window, bool enabled) {
    auto material = enabled ? DWMSBT_TRANSIENTWINDOW : DWMSBT_NONE;
    const bool supported = SUCCEEDED(DwmSetWindowAttribute(window, DWMWA_SYSTEMBACKDROP_TYPE, &material, sizeof(material)));
    const MARGINS margins = enabled && supported ? MARGINS {-1, -1, -1, -1} : MARGINS {};
    const bool extended = SUCCEEDED(DwmExtendFrameIntoClientArea(window, &margins));
    if (enabled && supported && !extended) {
        material = DWMSBT_NONE;
        DwmSetWindowAttribute(window, DWMWA_SYSTEMBACKDROP_TYPE, &material, sizeof(material));
    }
    return enabled && supported && extended;
}

LRESULT CALLBACK paintNativeControl(HWND child, UINT message, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR subclassId, DWORD_PTR acrylic) {
    if (message == WM_NCDESTROY) RemoveWindowSubclass(child, paintNativeControl, subclassId);
    if (*reinterpret_cast<const bool*>(acrylic)) {
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT && wParam == 0) {
            PAINTSTRUCT paint {};
            const HDC target = BeginPaint(child, &paint);
            RECT client {};
            GetClientRect(child, &client);
            HDC buffer = nullptr;
            const auto buffered = BeginBufferedPaint(target, &client, BPBF_TOPDOWNDIB, nullptr, &buffer);
            DefSubclassProc(child, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(buffered ? buffer : target),
                            PRF_CLIENT | PRF_ERASEBKGND);
            if (buffered) {
                // Standard controls paint RGB only. Keep their text, backgrounds, and arrows opaque on Acrylic.
                BufferedPaintSetAlpha(buffered, nullptr, 255);
                EndBufferedPaint(buffered, TRUE);
            }
            EndPaint(child, &paint);
            return 0;
        }
    }
    return DefSubclassProc(child, message, wParam, lParam);
}

class Canvas {
public:
    Canvas(HDC dc, const FontSet& fonts, const Palette& colors, int textViewportWidth = 0)
        : dc(dc), fonts(fonts), colors(colors), textViewportWidth(textViewportWidth) {
        SetBkMode(dc, TRANSPARENT);
    }

    void offsetX(int x) const { OffsetWindowOrgEx(dc, -x, 0, nullptr); }

    void icon(HICON icon, RECT area) const {
        if (icon) DrawIconEx(dc, area.left, area.top, icon, area.right - area.left, area.bottom - area.top,
                             0, nullptr, DI_NORMAL);
    }

    void box(RECT area, COLORREF fill, COLORREF border, int radius = 12) const {
        SetDCBrushColor(dc, fill);
        SetDCPenColor(dc, border);
        RoundRect(dc, area.left, area.top, area.right, area.bottom, radius, radius);
    }

    void ellipse(RECT area, COLORREF fill, COLORREF border) const {
        SetDCBrushColor(dc, fill);
        SetDCPenColor(dc, border);
        Ellipse(dc, area.left, area.top, area.right, area.bottom);
    }

    void stroke(int x1, int y1, int x2, int y2, COLORREF color) const {
        SetDCPenColor(dc, color);
        MoveToEx(dc, x1, y1, nullptr);
        LineTo(dc, x2, y2);
    }

    void check(int x, int y, COLORREF ink) const {
        SetDCPenColor(dc, ink);
        const auto pen = CreatePen(PS_SOLID, 2, ink);
        const auto previous = pen ? SelectObject(dc, pen) : nullptr;
        const POINT points[] {{x - 5, y}, {x - 1, y + 4}, {x + 6, y - 4}};
        Polyline(dc, points, static_cast<int>(std::size(points)));
        if (pen) {
            SelectObject(dc, previous);
            DeleteObject(pen);
        }
    }

    void answerMark(RECT area, bool correct) const {
        const auto ink = correct ? colors.successColor : colors.errorColor;
        box(area, colors.surface, ink, 16);
        const int x = (area.left + area.right) / 2;
        const int y = (area.top + area.bottom) / 2;
        const auto pen = CreatePen(PS_SOLID, 3, ink);
        const auto previous = pen ? SelectObject(dc, pen) : nullptr;
        if (correct) {
            const POINT check[] {{x - 7, y}, {x - 2, y + 5}, {x + 7, y - 5}};
            Polyline(dc, check, static_cast<int>(std::size(check)));
        } else {
            const POINT down[] {{x - 5, y - 5}, {x + 5, y + 5}};
            const POINT up[] {{x - 5, y + 5}, {x + 5, y - 5}};
            Polyline(dc, down, static_cast<int>(std::size(down)));
            Polyline(dc, up, static_cast<int>(std::size(up)));
        }
        if (pen) {
            SelectObject(dc, previous);
            DeleteObject(pen);
        }
    }

    void transportIcon(TransportIcon icon, RECT area, COLORREF color) const {
        const int x = (area.left + area.right) / 2;
        const int y = (area.top + area.bottom) / 2;
        if (icon == TransportIcon::Pause) {
            box(rect(x - 7, y - 9, 5, 18), color, color, 1);
            box(rect(x + 2, y - 9, 5, 18), color, color, 1);
            return;
        }
        SetDCBrushColor(dc, color);
        SetDCPenColor(dc, color);
        if (icon == TransportIcon::Play) {
            const POINT triangle[] {{x - 5, y - 9}, {x + 9, y}, {x - 5, y + 9}};
            Polygon(dc, triangle, static_cast<int>(std::size(triangle)));
            return;
        }

        const int direction = icon == TransportIcon::Rewind ? -1 : 1;
        const auto point = [&](int dx, int dy) -> POINT { return {x + direction * dx, y + dy}; };
        const POINT curve[] {point(-12, -4), point(-6, -15), point(5, -15), point(12, -5)};
        const POINT arrow[] {point(12, -12), point(12, -5), point(5, -5)};
        const auto pen = CreatePen(PS_SOLID, 2, color);
        const auto previous = pen ? SelectObject(dc, pen) : nullptr;
        PolyBezier(dc, curve, static_cast<DWORD>(std::size(curve)));
        Polyline(dc, arrow, static_cast<int>(std::size(arrow)));
        if (pen) {
            SelectObject(dc, previous);
            DeleteObject(pen);
        }
        label(std::to_wstring(seekStepSeconds), rect(x - 12, y - 2, 24, 20), Font::Bold, color, DT_CENTER);
    }

    bool hasActionIcons() const { return fonts[static_cast<std::size_t>(Font::Icon)] != nullptr; }

    int textWidth(std::wstring_view value, Font font) const {
        const int saved = beginText();
        SelectObject(dc, fonts[static_cast<std::size_t>(font)]);
        SIZE size {};
        GetTextExtentPoint32W(dc, value.data(), static_cast<int>(value.size()), &size);
        if (!saved) return size.cx;
        RestoreDC(dc, saved);
        return MulDiv(size.cx, width, textViewportWidth);
    }

    void label(std::wstring_view value, RECT area, Font font, std::optional<COLORREF> color = {}, UINT align = DT_LEFT) const {
        drawText(value, area, font, color.value_or(colors.textColor),
                 align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    void keycap(std::wstring_view key, int right, int top, bool highlighted, COLORREF border) const {
        const int keyWidth = std::clamp(textWidth(key, Font::Small) + 12, 30, 80);
        const int left = right - keyWidth;
        box(rect(left, top, keyWidth, 24), highlighted ? colors.selected : colors.surface, border, 6);
        label(key, rect(left + 3, top, keyWidth - 6, 23), Font::Small,
              highlighted ? colors.selectedText : colors.muted, DT_CENTER);
    }

    void paragraph(std::wstring_view value, RECT area, Font font, std::optional<COLORREF> color = {}) const {
        drawText(value, area, font, color.value_or(colors.muted), DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

private:
    int beginText() const {
        if (!textViewportWidth) return 0;
        const int saved = SaveDC(dc);
        if (saved) {
            SetMapMode(dc, MM_TEXT);
            SetWindowOrgEx(dc, 0, 0, nullptr);
            SetViewportOrgEx(dc, 0, 0, nullptr);
        }
        return saved;
    }

    void drawText(std::wstring_view value, RECT area, Font font, COLORREF color, UINT flags) const {
        POINT corners[] {{area.left, area.top}, {area.right, area.bottom}};
        // Keep layout scaling for the bounds, then measure and draw glyphs in device pixels.
        const int saved = textViewportWidth && LPtoDP(dc, corners, 2) ? beginText() : 0;
        if (saved) area = {corners[0].x, corners[0].y, corners[1].x, corners[1].y};
        SelectObject(dc, fonts[static_cast<std::size_t>(font)]);
        SetTextColor(dc, color);
        DrawTextW(dc, value.data(), static_cast<int>(value.size()), &area, flags);
        if (saved) RestoreDC(dc, saved);
    }

    HDC dc;
    const FontSet& fonts;
    const Palette& colors;
    int textViewportWidth;
};

class App {
public:
    App();
    ~App();
    int run(HINSTANCE instance, int show);

private:
    struct EncodedPreparation {
        fs::path track;
        std::size_t profile;
        std::future<void> finished;
        std::jthread worker;
        bool replaceWhenStopped = false;
    };

    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT message(UINT message, WPARAM wParam, LPARAM lParam);
    void paint();
    void draw(Canvas& canvas);
    void setup(Canvas& canvas);
    void advancedSetup(Canvas& canvas, bool hearingMode);
    void collapseAdvancedSetup();
    void drawNumberInput(Canvas& canvas, int id, RECT area, bool valid);
    void listening(Canvas& canvas);
    void results(Canvas& canvas);
    void hearingSetup(Canvas& canvas);
    void hearingListening(Canvas& canvas);
    void hearingResults(Canvas& canvas);
    std::wstring frequencyLabel(int hz) const;
    std::wstring ageBandLabel(const HearingFrequency& frequency) const;
    void library(Canvas& canvas);
    void preferences(Canvas& canvas);
    void appearance(Canvas& canvas);
    void shortcuts(Canvas& canvas);
    void languages(Canvas& canvas);
    void sessionOptions(Canvas& canvas);
    void audioSettings(Canvas& canvas);
    void about(Canvas& canvas);
    void openLink(const wchar_t* url);
    void button(Canvas& canvas, int id, RECT area, std::wstring_view label, Style style = Style::Normal,
                bool enabled = true, Font font = Font::Bold);
    void iconButton(Canvas& canvas, int id, RECT area, ActionIcon icon, std::wstring_view label,
                    Style style = Style::Normal, bool enabled = true, Font font = Font::Bold);
    void choice(Canvas& canvas, Hit hit, std::wstring_view label, std::wstring_view detail = {}, Font font = Font::Bold);
    COLORREF buttonFace(Canvas& canvas, int id, RECT area, Style style, bool enabled);
    void sample(Canvas& canvas, int side, RECT area);
    void transport(Canvas& canvas, Player::State state);
    bool canCompareWaveforms() const {
        return session && (session->mode == Mode::Abx || session->trial.response >= 0);
    }
    void openWaveformWindow();
    void closeWaveformWindow();
    void paintWaveformWindow();
    RECT waveformThumb(const WaveformLayout& layout) const;
    void setWaveformView(std::size_t start, std::size_t span);
    void zoomWaveform(bool zoomIn);
    void panWaveform(int x, const WaveformLayout& layout);
    LRESULT waveformMessage(UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK waveformProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    void updateLanguage();
    bool updatePaintFonts(int viewportHeight);
    void updateAppearance();
    void chooseAccentColor();
    void chooseFfmpeg();
    void setFfmpeg(fs::path executable);
    HWND numberEditFor(int id) const;
    bool isNumberEdit(HWND edit) const { return edit && edit == numberEditFor(GetDlgCtrlID(edit)); }
    void layoutNativeControls();
    void commitCodecSelection();
    void restoreCodecSelection();
    void readLadderCount(HWND edit, unsigned& savedCount, bool& valid);
    void readCacheLimit();
    static void stepNumber(HWND edit, std::size_t value, std::size_t minimum, std::size_t maximum, int delta);
    std::wstring_view t(Text id) const { return locale.get(id); }
    std::wstring profileLabel(const Profile& profile) const;
    std::wstring_view scenarioLabel(const Profile& profile) const;

    void click(int id);
    void key(int key, bool repeat);
    void navigate(bool backwards);
    void save();
    void importTracks();
    std::size_t bundledTrackCount() const { return settings.includeBundled ? bundledTracks.size() : 0; }
    std::size_t trackCount() const { return bundledTrackCount() + settings.tracks.size(); }
    int setupOffset() const { return session || hearing ? 0 : secondaryPanelOffset; }
    const fs::path& trackPath(std::size_t index) const;
    std::wstring trackTitle(std::size_t index) const;
    std::optional<std::size_t> firstTrackIndex() const;
    std::optional<Session> makeCodecSession(std::mt19937_64& generator) const;
    void start();
    void advanceTrial(Advance action, bool autoplay = false, std::optional<std::size_t> track = {});
    void prepare(bool autoplay = false, bool reuseAudio = false);
    void loadTrialAudio(bool autoplay);
    void prefetchFirstAudio();
    void prefetchNextAudio();
    void scheduleEncode(const std::optional<Trial>& trial);
    void poll();
    void finish(bool restart);
    void playHearing(bool reference = false);
    void stopHearingPlayback();
    void pollHearingPlayback();
    void selectTrack(std::size_t index);
    void choose(int side);
    void movePlayhead(long long frame);
    std::size_t timelineFrame(int x) const;
    std::optional<LoopRange> draggedLoop(int x) const;
    void setLoop(std::optional<LoopRange> range);

    HWND window = nullptr;
    HICON headerIcon = nullptr;
    HWND codecPicker = nullptr;
    NumberInput ladderCount;
    NumberInput hearingLadderCount;
    NumberInput cacheLimit;
    HFONT controlFont = nullptr;
    int controlFontHeight = 0;
    bool acrylicBackdrop = false;
    unsigned backdropOpacity = 0;
    FontSet fonts {};
    FontSet paintFonts {};
    int paintFontViewportHeight = 0;
    Palette colors = lightColors;
    Settings settings;
    const std::vector<BundledTrack> bundledTracks = loadBundledTracks();
    Localizer locale;
    Language systemLanguage = Language::English;
    Player player;
    std::mt19937_64 random {std::random_device{}()};
    std::optional<Session> session;
    std::optional<HearingSession> hearing;
    std::optional<std::size_t> playingToneFrames;
    AudioIssue hearingError = AudioIssue::None;
    bool hearingActive = false;
    bool trialPlayed = false;
    fs::path firstTrack;
    Panel panel = Panel::Main;
    PreferencePage preferencePage = PreferencePage::Appearance;
    std::shared_ptr<PreparedAudio> audio;
    EncodedAudioCache encodedAudioCache;
    std::mutex resultMutex;
    std::optional<PreparedResult> prepared;
    std::optional<EncodedPreparation> nextEncoded;
    std::jthread preparation;
    std::vector<Hit> hits;
    AudioError error;
    std::wstring status;
    POINT pointer {-1, -1};
    int selected = 0;
    int lastAB = 0;
    int focused = 0;
    int pressed = 0;
    int dragStartX = 0;
    int dragCurrentX = 0;
    int capturing = -1;
    std::size_t page = 0;
    std::optional<std::size_t> requestedTrack;
    std::optional<LoopRange> clip;
    std::optional<std::size_t> loopStart;
    std::optional<std::size_t> draftCacheLimitMiB;
    bool active = false;
    bool advancedSetupOpen = false;
    bool validLadderCount = true;
    bool validHearingLadderCount = true;
    bool restartPending = false;
    bool playWhenPrepared = false;
    bool tracking = false;
    bool dirty = true;
    bool wasPlaying = false;
    HWND waveformWindow = nullptr;
    std::size_t waveformViewStart = 0;
    std::size_t waveformViewEnd = 0;
    WaveformControl waveformPressed = WaveformControl::None;
    int waveformDragX = 0;
    std::size_t waveformDragFrame = 0;
    int waveformWheelDelta = 0;

    static constexpr std::size_t pageSize = 8;
    static constexpr int timelineStart = 82;
    static constexpr int timelineEnd = 702;
    static constexpr RECT seekArea = rect(timelineStart - 5, 398, timelineEnd - timelineStart + 11, 51);
    static constexpr RECT codecPickerArea = rect(65, 302, 234, 34);
    static constexpr RECT advancedSetupArea(bool hearingMode) { return rect(65, hearingMode ? 510 : 454, 652, 35); }
    static constexpr RECT ladderCountArea(bool hearingMode) { return rect(635, advancedSetupArea(hearingMode).bottom + 10, 82, 27); }
    static constexpr RECT cacheLimitArea = rect(408, 427, 180, 35);
};

App::App() {
    settings.load();
    draftCacheLimitMiB = settings.cacheLimitMiB;
    encodedAudioCache.setByteLimit(settings.cacheLimitMiB * bytesPerMiB);
    updateLanguage();
}

void App::updateAppearance() {
    HIGHCONTRASTW contrast {};
    contrast.cbSize = sizeof(contrast);
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON);
    const bool windowsDark = windowsPersonalization(L"AppsUseLightTheme", 1) == 0;
    const bool dark = !highContrast && (settings.theme == ThemeSetting::Dark ||
        (settings.theme == ThemeSetting::System && windowsDark));
    colors = highContrast ? contrastColors() : dark ? darkColors : lightColors;
    if (!highContrast && settings.accentColor) {
        colors.accent = *settings.accentColor;
        colors.primary = colors.accent;
        colors.primaryHover = blendColor(colors.accent, RGB(0, 0, 0), 88);
        colors.primaryText = readableTextColor(colors.primary);
        colors.selected = blendColor(colors.accent, colors.surface, 16);
        colors.selectedHover = blendColor(colors.accent, colors.surface, 24);
        colors.selectedBorder = colors.accent;
        colors.selectedText = readableTextColor(colors.selected);
        colors.clipWaveform = blendColor(colors.accent, colors.surface, 52);
    }

    const BOOL darkFrame = dark;
    const bool overrideCaption = settings.theme != ThemeSetting::System && !highContrast;
    const COLORREF title = overrideCaption ? colors.textColor : DWMWA_COLOR_DEFAULT;
    const bool transparency = !highContrast && windowsPersonalization(L"EnableTransparency", 1) != 0;
    backdropOpacity = dark == windowsDark ? 64 : 204;
    for (const HWND target : {window, waveformWindow}) {
        if (!target) continue;
        DwmSetWindowAttribute(target, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkFrame, sizeof(darkFrame));
        if (target == window) acrylicBackdrop = setAcrylicBackdrop(window, transparency);
        const COLORREF caption = overrideCaption && (target != window || !acrylicBackdrop) ? colors.background : DWMWA_COLOR_DEFAULT;
        DwmSetWindowAttribute(target, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
        DwmSetWindowAttribute(target, DWMWA_TEXT_COLOR, &title, sizeof(title));
        RedrawWindow(target, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
    }
}

void App::updateLanguage() {
    systemLanguage = resolveLanguage(LanguageSetting::Auto);
    const Language next = settings.language == LanguageSetting::Auto ? systemLanguage : resolveLanguage(settings.language);
    if (fonts[0] && next == locale.language()) return;
    locale = Localizer(next);
    paintFontViewportHeight = 0;
    for (HFONT existing : fonts) if (existing) DeleteObject(existing);
    const bool chinese = next == Language::SimplifiedChinese;
    const wchar_t* uiFamily = chinese ? L"Microsoft YaHei UI" : L"Segoe UI";
    const auto font = [&](Font type, int size, int weight, const wchar_t* family) {
        fonts[static_cast<std::size_t>(type)] = CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, family);
    };
    font(Font::Small, 13, FW_NORMAL, uiFamily);
    font(Font::Body, 16, FW_NORMAL, uiFamily);
    font(Font::Bold, 16, FW_SEMIBOLD, uiFamily);
    font(Font::Title, 27, FW_SEMIBOLD, uiFamily);
    font(Font::Hero, 35, FW_SEMIBOLD, uiFamily);
    font(Font::Sample, 48, FW_SEMIBOLD, uiFamily);
    font(Font::Mono, 14, FW_NORMAL, chinese ? uiFamily : L"Consolas");
    font(Font::Chinese, 16, FW_SEMIBOLD, L"Microsoft YaHei UI");
    auto& icons = fonts[static_cast<std::size_t>(Font::Icon)];
    icons = createIconFont(L"Segoe Fluent Icons");
    if (!icons) icons = createIconFont(L"Segoe MDL2 Assets");
}

bool App::updatePaintFonts(int viewportHeight) {
    if (paintFontViewportHeight == viewportHeight) return true;

    FontSet next {};
    for (std::size_t i = 0; i < fonts.size(); ++i) {
        if (!fonts[i]) continue;
        LOGFONTW info {};
        if (GetObjectW(fonts[i], sizeof(info), &info)) {
            info.lfHeight = std::min(-1, MulDiv(info.lfHeight, viewportHeight, height));
            next[i] = CreateFontIndirectW(&info);
        }
        if (!next[i]) {
            for (const auto font : next) if (font) DeleteObject(font);
            return false;
        }
    }
    for (const auto font : paintFonts) if (font) DeleteObject(font);
    paintFonts = next;
    paintFontViewportHeight = viewportHeight;
    return true;
}

void App::chooseAccentColor() {
    COLORREF customColors[16] {};
    CHOOSECOLORW chooser {};
    chooser.lStructSize = sizeof(chooser);
    chooser.hwndOwner = window;
    chooser.rgbResult = settings.accentColor.value_or(colors.accent);
    chooser.lpCustColors = customColors;
    chooser.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (!ChooseColorW(&chooser)) return;
    settings.accentColor = chooser.rgbResult;
    updateAppearance();
    save();
    dirty = true;
}

App::~App() {
    closeWaveformWindow();
    if (preparation.joinable()) {
        preparation.request_stop();
        preparation.join();
    }
    for (HFONT font : fonts) DeleteObject(font);
    for (HFONT font : paintFonts) DeleteObject(font);
    if (controlFont) DeleteObject(controlFont);
    if (headerIcon) DestroyIcon(headerIcon);
}

HWND App::numberEditFor(int id) const {
    switch (id) {
    case LadderTrialCount: return ladderCount.edit;
    case HearingLadderTrialCount: return hearingLadderCount.edit;
    case CacheLimitEdit: return cacheLimit.edit;
    default: return nullptr;
    }
}

void App::layoutNativeControls() {
    if (!codecPicker || !ladderCount.edit || !hearingLadderCount.edit || !cacheLimit.edit) return;
    const auto layout = Layout::forWindow(window);
    const int fontHeight = std::max(1, MulDiv(16, layout.h, height));
    if (fontHeight != controlFontHeight) {
        const auto font = CreateFontW(-fontHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        if (font) {
            for (const auto child : {codecPicker, ladderCount.edit, hearingLadderCount.edit, cacheLimit.edit}) {
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            }
            if (controlFont) DeleteObject(controlFont);
            controlFont = font;
            controlFontHeight = fontHeight;
        }
    }
    const int itemHeight = std::max(1, MulDiv(24, layout.h, height));
    const int fieldHeight = std::max(itemHeight, MulDiv(codecPickerArea.bottom - codecPickerArea.top, layout.h, height) - 6);
    constexpr int visibleItems = static_cast<int>(std::min<std::size_t>(codecs.size(), 8));
    const int offset = setupOffset();
    MoveWindow(codecPicker, layout.x + MulDiv(codecPickerArea.left + offset, layout.w, width),
               layout.y + MulDiv(codecPickerArea.top, layout.h, height),
               MulDiv(codecPickerArea.right - codecPickerArea.left, layout.w, width), fieldHeight + visibleItems * itemHeight + 10, TRUE);
    ComboBox_SetItemHeight(codecPicker, 0, itemHeight);
    ComboBox_SetItemHeight(codecPicker, -1, fieldHeight);

    const auto place = [&](const NumberInput& input, RECT area, int offset) {
        const int x = layout.x + MulDiv(area.left + offset + 4, layout.w, width);
        const int y = layout.y + MulDiv((area.top + area.bottom - 20) / 2, layout.h, height);
        const int innerWidth = MulDiv(area.right - area.left - 8, layout.w, width);
        const int spinnerWidth = input.spinner ? MulDiv(18, layout.w, width) : 0;
        MoveWindow(input.edit, x, y, innerWidth - spinnerWidth, MulDiv(20, layout.h, height), TRUE);
        if (input.spinner) {
            const int spinnerY = layout.y + MulDiv(area.top + 2, layout.h, height);
            const int spinnerHeight = MulDiv(area.bottom - area.top - 4, layout.h, height);
            MoveWindow(input.spinner, x + innerWidth - spinnerWidth, spinnerY, spinnerWidth, spinnerHeight, TRUE);
        }
    };
    place(ladderCount, ladderCountArea(false), offset);
    place(hearingLadderCount, ladderCountArea(true), offset);
    place(cacheLimit, cacheLimitArea, secondaryPanelOffset);
}

void App::commitCodecSelection() {
    const int selected = ComboBox_GetCurSel(codecPicker);
    if (selected < 0 || selected >= static_cast<int>(codecs.size()) || settings.codec == codecs[selected]) return;
    settings.codec = codecs[selected];
    status.clear();
    save();
    prefetchFirstAudio();
    dirty = true;
}

void App::restoreCodecSelection() {
    const auto selected = std::find(codecs.begin(), codecs.end(), settings.codec);
    ComboBox_SetCurSel(codecPicker, static_cast<int>(selected - codecs.begin()));
}

void App::readLadderCount(HWND edit, unsigned& savedCount, bool& valid) {
    wchar_t input[5] {};
    const int length = GetWindowTextW(edit, input, static_cast<int>(std::size(input)));
    const bool digits = length > 0 && length <= 3 && std::all_of(input, input + length,
        [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
    const auto count = digits ? std::wcstoul(input, nullptr, 10) : 0;
    valid = count > 0 && count <= Session::maxTrialsPerLevel;
    if (valid && savedCount != count) {
        savedCount = static_cast<unsigned>(count);
        save();
    }
    dirty = true;
}

void App::readCacheLimit() {
    wchar_t input[std::numeric_limits<std::size_t>::digits10 + 2] {};
    const int length = GetWindowTextLengthW(cacheLimit.edit);
    draftCacheLimitMiB.reset();
    if (length > 0 && length < static_cast<int>(std::size(input)) &&
        GetWindowTextW(cacheLimit.edit, input, static_cast<int>(std::size(input))) == length) {
        draftCacheLimitMiB = parseCacheLimit(std::wstring_view(input, length));
    }
    dirty = true;
}

void App::stepNumber(HWND edit, std::size_t value, std::size_t minimum, std::size_t maximum, int delta) {
    if (delta > 0) value += std::min(static_cast<std::size_t>(delta), maximum - value);
    else value -= std::min(static_cast<std::size_t>(-static_cast<long long>(delta)), value - minimum);
    SetWindowTextW(edit, std::to_wstring(value).c_str());
}

void App::button(Canvas& canvas, int id, RECT area, std::wstring_view label, Style style, bool enabled, Font font) {
    const auto ink = buttonFace(canvas, id, area, style, enabled);
    area.left += 5;
    area.right -= 5;
    canvas.label(label, area, font, ink, DT_CENTER);
}

void App::iconButton(Canvas& canvas, int id, RECT area, ActionIcon icon, std::wstring_view label,
                     Style style, bool enabled, Font font) {
    if (!canvas.hasActionIcons()) {
        button(canvas, id, area, label, style, enabled, font);
        return;
    }
    const auto ink = buttonFace(canvas, id, area, style, enabled);
    constexpr int iconWidth = 22;
    constexpr int gap = 8;
    const int labelWidth = std::min(canvas.textWidth(label, font) + 4,
                                    static_cast<int>(area.right - area.left) - iconWidth - gap - 16);
    const int x = (area.left + area.right - iconWidth - gap - labelWidth) / 2;
    const auto glyph = static_cast<wchar_t>(icon);
    canvas.label(std::wstring_view(&glyph, 1), rect(x, area.top, iconWidth, area.bottom - area.top), Font::Icon, ink, DT_CENTER);
    canvas.label(label, rect(x + iconWidth + gap, area.top, labelWidth, area.bottom - area.top), font, ink);
}

void App::choice(Canvas& canvas, Hit hit, std::wstring_view label, std::wstring_view detail, Font font) {
    hits.push_back(hit);
    const auto area = hit.area;
    const bool hot = PtInRect(&area, pointer);
    const bool focus = focused == hit.id;
    const auto fill = hot ? colors.raised : colors.surface;
    if (hot || focus) canvas.box(area, fill, focus ? colors.accent : fill, 8);

    const int x = area.left + 18;
    const int y = detail.empty() ? (area.top + area.bottom) / 2 : area.top + 15;
    const auto marker = rect(x - 9, y - 9, 18, 18);
    if (hit.role == ControlRole::Radio) {
        canvas.ellipse(marker, fill, hit.checked ? colors.accent : colors.muted);
        if (hit.checked) canvas.ellipse(rect(x - 4, y - 4, 8, 8), colors.accent, colors.accent);
    } else {
        canvas.box(marker, hit.checked ? colors.primary : fill, hit.checked ? colors.primary : colors.muted, 4);
        if (hit.checked) canvas.check(x, y, colors.primaryText);
    }
    const int labelX = area.left + 36;
    const int labelWidth = area.right - labelX - 4;
    canvas.label(label, rect(labelX, y - 11, labelWidth, 22), font);
    if (!detail.empty()) canvas.label(detail, rect(labelX, y + 12, labelWidth, 19), Font::Small, colors.muted);
}

COLORREF App::buttonFace(Canvas& canvas, int id, RECT area, Style style, bool enabled) {
    const bool hot = enabled && PtInRect(&area, pointer);
    COLORREF fill = hot ? colors.hovered : colors.raised;
    COLORREF border = colors.line;
    COLORREF ink = enabled ? colors.textColor : colors.disabled;
    if (style == Style::Quiet) fill = hot ? colors.raised : colors.surface;
    if (style == Style::Flat && !hot) border = fill;
    if (style == Style::Selected && enabled) {
        fill = hot ? colors.selectedHover : colors.selected;
        border = colors.selectedBorder;
        ink = colors.selectedText;
    }
    if (style == Style::Primary && enabled) {
        fill = hot ? colors.primaryHover : colors.primary;
        border = fill;
        ink = colors.primaryText;
    }
    if (enabled && focused == id) border = colors.textColor;
    if (enabled) hits.push_back({id, area});
    canvas.box(area, fill, border, 8);
    return ink;
}

std::wstring App::profileLabel(const Profile& profile) const {
    auto bitrate = std::to_wstring(profile.bitrate) + L" kbps";
    return profile.codec == Codec::Mp3 ? locale.sampleRate(profile.sampleRate) + L" / " + bitrate : bitrate;
}

std::wstring_view App::scenarioLabel(const Profile& profile) const {
    if (profile.scenario == Scenario::None) return {};
    return t(scenarioNames[static_cast<std::size_t>(profile.scenario) - 1]);
}

void App::draw(Canvas& canvas) {
    hits.clear();
    canvas.icon(headerIcon ? headerIcon : reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON)), rect(36, 24, 42, 42));
    canvas.label(L"Golden Ear", rect(86, 19, 268, 38), Font::Title);
    canvas.label(t(Text::Tagline), rect(88, 57, 268, 18), Font::Small, colors.muted);
    iconButton(canvas, Home, rect(607, 26, 170, 40), ActionIcon::Home,
               t(Text::Home), panel == Panel::Main ? Style::Selected : Style::Quiet);
    iconButton(canvas, Library, rect(789, 26, 170, 40), ActionIcon::Library,
               t(Text::Library), panel == Panel::Library ? Style::Selected : Style::Quiet);
    iconButton(canvas, Preferences, rect(971, 26, 170, 40), ActionIcon::Settings,
               t(Text::Preferences), panel == Panel::Preferences ? Style::Selected : Style::Quiet);
    canvas.stroke(39, 91, 1141, 91, colors.line);
    const int offset = panel == Panel::Main ? setupOffset() : secondaryPanelOffset;
    const auto firstHit = hits.size();
    canvas.offsetX(offset);
    pointer.x -= offset;
    canvas.box(panelArea, colors.surface, colors.line, 17);
    if (panel == Panel::Library) library(canvas);
    else if (panel == Panel::Preferences) preferences(canvas);
    else if (hearingActive) hearingListening(canvas);
    else if (active) listening(canvas);
    else setup(canvas);
    pointer.x += offset;
    canvas.offsetX(-offset);
    for (std::size_t i = firstHit; i < hits.size(); ++i) OffsetRect(&hits[i].area, offset, 0);

    if (panel == Panel::Main && (session || hearing)) {
        canvas.box(rect(762, 110, 379, 574), colors.surface, colors.line, 17);
        if (hearing) hearingResults(canvas);
        else results(canvas);
    }
    if (!status.empty()) canvas.label(status, rect(40, 697, 1101, 25), Font::Small, colors.muted);
}

void App::advancedSetup(Canvas& canvas, bool hearingMode) {
    const auto area = advancedSetupArea(hearingMode);
    const auto ink = buttonFace(canvas, ToggleAdvancedSetup, area, Style::Quiet, true);
    canvas.label(t(Text::AdvancedOptions), rect(area.left + 14, area.top, area.right - area.left - 46, area.bottom - area.top),
                 Font::Bold, ink);
    const int chevronX = area.right - 19;
    const int chevronY = (area.top + area.bottom) / 2;
    const int direction = advancedSetupOpen ? -1 : 1;
    canvas.stroke(chevronX - 5, chevronY - 2 * direction, chevronX, chevronY + 3 * direction, ink);
    canvas.stroke(chevronX, chevronY + 3 * direction, chevronX + 6, chevronY - 3 * direction, ink);
    if (!advancedSetupOpen) return;

    const bool ladder = (hearingMode ? settings.hearingDifficulty : settings.difficulty) == Difficulty::Ladder;
    const auto countArea = ladderCountArea(hearingMode);
    const int row = countArea.top - 5;
    canvas.label(t(Text::Difficulty), rect(65, row, 108, 37), Font::Bold);
    choice(canvas, {DifficultyBase + 1, rect(177, row, 124, 37), ControlRole::Radio, ladder, DifficultyBase}, t(Text::Ladder));
    choice(canvas, {DifficultyBase, rect(309, row, 120, 37), ControlRole::Radio, !ladder, DifficultyBase}, t(Text::Random));

    const bool valid = !ladder || (hearingMode ? validHearingLadderCount : validLadderCount);
    if (ladder) {
        canvas.label(t(hearingMode ? Text::HearingTrialsPerFrequency : Text::TrialsPerLevel),
                     rect(435, countArea.top, 188, 27), Font::Body, colors.textColor, DT_RIGHT);
        drawNumberInput(canvas, hearingMode ? HearingLadderTrialCount : LadderTrialCount, countArea, valid);
    }
    const auto help = hearingMode ? (ladder ? Text::HearingLadderDescription : Text::HearingRandomDescription)
                                  : (ladder ? Text::LadderDescription : Text::RandomDescription);
    const auto limit = hearingMode ? HearingSession::maxTrialsPerFrequency : Session::maxTrialsPerLevel;
    const auto message = valid ? std::wstring(t(help)) : locale.format(Text::TrialsPerLevelInvalid, limit);
    canvas.label(message, rect(65, row + 37, 652, 19), Font::Small, valid ? colors.muted : colors.errorColor);

    if (!hearingMode) {
        choice(canvas, {TogglePractice, rect(65, row + 58, 652, 48), ControlRole::Checkbox, settings.practice},
               t(Text::PracticeMode), t(Text::PracticeHelp));
    }
}

void App::drawNumberInput(Canvas& canvas, int id, RECT area, bool valid) {
    const auto border = !valid ? colors.errorColor : focused == id ? colors.accent : colors.line;
    canvas.box(area, colors.raised, border, 7);
    hits.push_back({id, area});
}

void App::collapseAdvancedSetup() {
    advancedSetupOpen = false;
    if (!validLadderCount) SetWindowTextW(ladderCount.edit, std::to_wstring(settings.trialsPerLevel).c_str());
    if (!validHearingLadderCount) SetWindowTextW(hearingLadderCount.edit, std::to_wstring(settings.hearingTrialsPerFrequency).c_str());
}

void App::setup(Canvas& canvas) {
    canvas.label(t(session || hearing ? Text::AnotherSession : Text::ListeningTestSetup), rect(64, 127, 654, 46), Font::Hero);
    canvas.label(t(Text::TestType), rect(65, 181, 650, 24), Font::Bold);
    for (int i = 0; i < static_cast<int>(modeNames.size()); ++i) {
        choice(canvas, {ModeBase + i, rect(65 + i * 220, 207, 212, 37), ControlRole::Radio,
                       static_cast<int>(settings.mode) == i, ModeBase}, t(modeNames[i]));
    }
    if (settings.mode == Mode::HearingRange) {
        hearingSetup(canvas);
        return;
    }
    constexpr std::array descriptions {Text::AbxDescription, Text::IdentifyDescription};
    canvas.label(t(descriptions[static_cast<std::size_t>(settings.mode)]), rect(65, 246, 650, 22), Font::Small, colors.muted);
    canvas.label(t(Text::Codec), rect(65, 276, 234, 24), Font::Bold);
    hits.push_back({CodecPicker, codecPickerArea});
    const auto first = firstTrackIndex();
    canvas.label(t(Text::TestTrack), rect(323, 276, 235, 24), Font::Bold);
    button(canvas, ChooseTrack, rect(576, 269, 141, 30), t(Text::ChooseTrack), Style::Quiet, trackCount() > 1, Font::Small);
    if (first) canvas.label(trackTitle(*first), rect(323, 302, 394, 34), Font::Body);
    else canvas.label(t(Text::AddTrackToBegin), rect(323, 302, 394, 34), Font::Small, colors.muted);
    canvas.label(t(Text::Profiles), rect(65, 344, 652, 24), Font::Bold);
    const int profileCount = std::popcount(profileMask(settings.codec));
    const int profileWidth = 660 / profileCount;
    int x = 65;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        const auto& profile = profiles[i];
        if (profile.codec != settings.codec) continue;
        const bool enabled = (settings.enabled & (1U << i)) != 0;
        const auto detail = profile.codec == Codec::Mp3 ? locale.sampleRate(profile.sampleRate) : std::wstring(scenarioLabel(profile));
        choice(canvas, {ProfileBase + static_cast<int>(i), rect(x, 372, profileWidth - 8, 49), ControlRole::Checkbox, enabled},
               std::to_wstring(profile.bitrate) + L" kbps", detail);
        x += profileWidth;
    }
    if (settings.codec != Codec::Mp3) canvas.label(t(Text::BluetoothHelp), rect(65, 423, 652, 22), Font::Small, colors.muted);
    advancedSetup(canvas, false);
    canvas.stroke(65, 606, 717, 606, colors.line);
    const auto tracks = trackCount();
    if (tracks) {
        canvas.label(locale.format(tracks == 1 ? Text::TrackReady : Text::TracksReady, tracks),
                     rect(65, 614, 250, 47), Font::Body, colors.muted);
    } else {
        canvas.paragraph(t(Text::AddTrackToBegin), rect(65, 621, 250, 40), Font::Small, colors.muted);
    }
    iconButton(canvas, Import, rect(326, 614, 190, 47), ActionIcon::Import, t(Text::ImportTracks));
    const bool valid = settings.difficulty != Difficulty::Ladder || validLadderCount;
    iconButton(canvas, Start, rect(526, 614, 191, 47), ActionIcon::Play, t(Text::StartSession), Style::Primary,
               tracks != 0 && valid && !preparation.joinable());
}

void App::results(Canvas& canvas) {
    canvas.label(t(Text::SessionResults), rect(785, 132, 334, 37), Font::Title);
    const bool practice = session ? session->practice : settings.practice;
    if (session) {
        const auto& s = *session;
        std::wstring meta(t(practice ? Text::PracticeMode : modeNames[static_cast<std::size_t>(s.mode)]));
        meta.append(L"  /  ").append(t(s.difficulty == Difficulty::Random ? Text::Random : Text::Ladder));
        meta.append(L"  /  ").append(t(active && !s.complete() ? Text::InProgress : Text::Finished));
        canvas.label(meta, rect(787, 174, 330, 26), Font::Small, colors.muted);
    } else {
        canvas.label(t(practice ? Text::PracticeMode : Text::NoScores), rect(787, 174, 330, 26), Font::Small, colors.muted);
    }
    canvas.stroke(787, 215, 1116, 215, colors.line);
    const auto codec = session ? profiles[session->enabled.front()].codec : settings.codec;
    canvas.label(locale.format(Text::ProfileColumn, codecName(codec)), rect(787, 227, 150, 23), Font::Small, colors.muted);
    if (practice) {
        canvas.label(t(Text::AnswersColumn), rect(1016, 227, 100, 23), Font::Small, colors.muted, DT_RIGHT);
    } else {
        canvas.label(t(Text::CorrectColumn), rect(933, 227, 81, 23), Font::Small, colors.muted, DT_CENTER);
        canvas.label(t(Text::PValueColumn), rect(1016, 227, 100, 23), Font::Small, colors.muted, DT_RIGHT);
    }
    int y = 254;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (session && std::find(session->enabled.begin(), session->enabled.end(), i) == session->enabled.end()) continue;
        const auto& profile = profiles[i];
        if (!session && (profile.codec != codec || (settings.enabled & (1U << i)) == 0)) continue;
        canvas.stroke(787, y, 1116, y, colors.line);
        const auto scenario = scenarioLabel(profile);
        canvas.label(profileLabel(profile), rect(787, y + 3, 146, 28), Font::Body);
        if (!scenario.empty()) canvas.label(scenario, rect(787, y + 25, 146, 20), Font::Small, colors.muted);
        if (practice) {
            const auto total = session ? session->scores[i].total : 0;
            canvas.label(total ? std::to_wstring(total) : L"—", rect(1016, y + 4, 100, 30), Font::Mono,
                         total ? colors.textColor : colors.muted, DT_RIGHT);
        } else if (session && session->scores[i].total) {
            const auto& score = session->scores[i];
            const double p = score.adjustedP(session->enabled.size());
            const auto evidence = evidenceLevel(p);
            const bool aboveChance = p < evidenceThreshold;
            canvas.label(std::to_wstring(score.correct) + L" / " + std::to_wstring(score.total), rect(933, y + 1, 81, 16), Font::Mono, colors.textColor, DT_CENTER);
            canvas.label(percent(score.correct, score.total), rect(933, y + 17, 81, 14), Font::Small, colors.muted, DT_CENTER);
            canvas.label(locale.pValue(p), rect(1016, y + 2, 100, 27), Font::Mono,
                         aboveChance ? colors.accent : colors.textColor, DT_RIGHT);
            canvas.label(locale.evidenceLabel(evidence), rect(936, y + 31, 180, 17), Font::Small,
                         aboveChance ? colors.accent : colors.muted, DT_RIGHT);
        } else {
            canvas.label(L"—", rect(933, y + 4, 81, 30), Font::Mono, colors.muted, DT_CENTER);
            canvas.label(L"—", rect(1016, y + 4, 100, 30), Font::Mono, colors.muted, DT_RIGHT);
        }
        y += 49;
    }
    canvas.stroke(787, y, 1116, y, colors.line);
    if (session) {
        const auto& s = *session;
        const auto counts = locale.format(Text::TrialCounts, s.answered, s.skipped, s.replaced);
        canvas.label(counts, rect(787, 517, 330, 24), Font::Small, colors.muted);
    }
    if (!practice) canvas.paragraph(t(Text::PValueHelp),
                                   rect(787, 551, 330, 46), Font::Small);
    if (active) {
        const bool complete = session->complete();
        if (settings.restartOnFinish) {
            button(canvas, Finish, rect(787, 601, 330, 33), t(complete ? Text::RestartSession : Text::FinishAndRestart), Style::Quiet);
        }
        if (!complete) {
            iconButton(canvas, BackToSetup, rect(787, settings.restartOnFinish ? 641 : 613, 330, settings.restartOnFinish ? 33 : 43),
                       ActionIcon::Back, t(Text::BackToSetup), Style::Quiet);
        }
    }
}

std::wstring App::frequencyLabel(int hz) const {
    return hz < 1000 ? std::to_wstring(hz) + L" Hz" : locale.sampleRate(hz);
}

std::wstring App::ageBandLabel(const HearingFrequency& frequency) const {
    if (frequency.ageBandStart == 0) return L"—";
    return locale.format(Text::HearingAgeYears, frequency.ageBandStart, frequency.ageBandStart + 9);
}

void App::hearingSetup(Canvas& canvas) {
    canvas.label(t(Text::HearingSetupHelp), rect(65, 246, 650, 22), Font::Small, colors.muted);
    canvas.label(t(Text::HearingFrequencies), rect(65, 276, 652, 24), Font::Bold);
    for (std::size_t i = 0; i < hearingFrequencies.size(); ++i) {
        const auto& frequency = hearingFrequencies[i];
        const int x = 65 + static_cast<int>(i % 4) * 165;
        const int y = 301 + static_cast<int>(i / 4) * 48;
        const bool selected = (settings.hearingEnabled & (1U << i)) != 0;
        const auto detail = frequency.ageBandStart ? ageBandLabel(frequency) : std::wstring();
        choice(canvas, {HearingFrequencyBase + static_cast<int>(i), rect(x, y, 157, 46), ControlRole::Checkbox, selected},
               frequencyLabel(frequency.hz), detail);
    }
    canvas.paragraph(t(Text::HearingAgeHelp), rect(65, 447, 652, 30), Font::Small);
    const auto volumeHelp = hearingError == AudioIssue::None ? Text::HearingVolumeHelp : audioMessage(hearingError);
    canvas.paragraph(t(volumeHelp), rect(65, 478, 652, 30), Font::Small,
                     hearingError == AudioIssue::None ? colors.muted : colors.errorColor);
    advancedSetup(canvas, true);
    canvas.stroke(65, 609, 717, 609, colors.line);
    const bool ladder = settings.hearingDifficulty == Difficulty::Ladder;
    const bool valid = !ladder || validHearingLadderCount;
    if (valid) {
        const auto perFrequency = ladder ? settings.hearingTrialsPerFrequency : HearingSession::defaultTrialsPerFrequency;
        const auto plan = perFrequency == 1 ? Text::HearingPlanOneTrial : Text::HearingPlan;
        canvas.paragraph(locale.format(plan, perFrequency, std::popcount(settings.hearingEnabled) * perFrequency),
                         rect(65, 627, 230, 32), Font::Small);
    }
    button(canvas, HearingReference, rect(301, 614, 215, 47),
           t(playingToneFrames ? Text::HearingPlaying : Text::HearingReference), Style::Quiet, !playingToneFrames, Font::Small);
    iconButton(canvas, Start, rect(526, 614, 191, 47), ActionIcon::Play, t(Text::StartSession), Style::Primary,
               valid && !playingToneFrames && !preparation.joinable());
}

void App::hearingListening(Canvas& canvas) {
    const auto& s = *hearing;
    const auto& trial = s.current();
    const auto& frequency = hearingFrequencies[trial.frequency];
    auto meta = locale.format(Text::HearingTrialOf, s.answers() + !trial.response, s.totalTrials());
    canvas.label(meta, rect(66, 131, 650, 24), Font::Mono, colors.accent);
    canvas.label(frequencyLabel(frequency.hz), rect(64, 156, 654, 66), Font::Sample);
    if (frequency.ageBandStart) {
        canvas.label(locale.format(Text::HearingAgeReference, frequency.ageBandStart, frequency.ageBandStart + 9),
                     rect(67, 227, 650, 28), Font::Body, colors.muted);
    }
    canvas.stroke(66, 275, 718, 275, colors.line);

    if (trial.response) {
        const bool correct = *trial.response == trial.beeps;
        canvas.label(t(correct ? Text::Correct : Text::Incorrect), rect(66, 298, 650, 39), Font::Title,
                     correct ? colors.accent : colors.errorColor);
        const auto feedback = trial.beeps == 1 ? Text::HearingOnePlayed : Text::HearingBeepsPlayed;
        canvas.label(locale.format(feedback, trial.beeps), rect(67, 344, 650, 27), Font::Body, colors.muted);
        iconButton(canvas, s.complete() ? BackToSetup : HearingNext, rect(66, 414, 235, 46),
                   s.complete() ? ActionIcon::Back : ActionIcon::Play,
                   t(s.complete() ? Text::BackToSetup : Text::NextTrial), Style::Primary);
        return;
    }

    canvas.label(t(Text::HearingQuestion), rect(66, 298, 650, 39), Font::Title);
    const auto playbackLabel = playingToneFrames ? Text::HearingPlaying : hearingError != AudioIssue::None ? Text::Retry :
        trialPlayed ? Text::HearingReplay : Text::HearingPlay;
    iconButton(canvas, HearingPlay, rect(66, 355, 235, 46), ActionIcon::Play, t(playbackLabel), Style::Primary, !playingToneFrames);
    if (hearingError != AudioIssue::None) {
        canvas.paragraph(t(audioMessage(hearingError)), rect(67, 414, 650, 52), Font::Small, colors.errorColor);
    }

    const bool canAnswer = trialPlayed && !playingToneFrames;
    for (int count = 0; count <= maxHearingBeeps; ++count) {
        const int id = HearingZero + count;
        const auto area = rect(66 + 165 * count, 500, 156, 45);
        const auto label = count == 1 ? Text::HearingOneBeep : Text::HearingBeepCount;
        const auto ink = buttonFace(canvas, id, area, Style::Normal, canAnswer);
        canvas.label(locale.format(label, count), rect(area.left + 18, area.top, 88, 45), Font::Bold, ink);
        const auto border = canAnswer && focused == id ? colors.textColor : colors.line;
        canvas.keycap(keyName(hearingAnswerKeys[count], locale), area.right - 14, area.top + 10, false, border);
    }
}

void App::hearingResults(Canvas& canvas) {
    canvas.label(t(Text::SessionResults), rect(785, 132, 334, 37), Font::Title);
    std::wstring meta(t(Text::NoScores));
    if (hearing) {
        meta = t(Text::HearingRange);
        meta.append(L"  /  ").append(t(hearing->difficulty == Difficulty::Random ? Text::Random : Text::Ladder));
        meta.append(L"  /  ").append(t(hearingActive && !hearing->complete() ? Text::InProgress : Text::Finished));
    }
    canvas.label(meta, rect(787, 174, 330, 26), Font::Small, colors.muted);
    canvas.stroke(787, 199, 1116, 199, colors.line);
    canvas.label(t(Text::HearingFrequencyColumn), rect(787, 200, 77, 23), Font::Small, colors.muted);
    canvas.label(t(Text::HearingAgeColumn), rect(864, 200, 75, 23), Font::Small, colors.muted);
    canvas.label(t(Text::CorrectColumn), rect(939, 200, 62, 23), Font::Small, colors.muted, DT_CENTER);
    canvas.label(t(Text::HearingFalseAlarmsColumn), rect(1001, 200, 60, 23), Font::Small, colors.muted, DT_CENTER);
    canvas.label(t(Text::HearingPValueColumn), rect(1061, 200, 55, 23), Font::Small, colors.muted, DT_RIGHT);

    int y = 224;
    int highest = 0;
    for (std::size_t i = 0; i < hearingFrequencies.size(); ++i) {
        if (hearing ? !hearing->includes(i) : (settings.hearingEnabled & (1U << i)) == 0) continue;
        const auto& frequency = hearingFrequencies[i];
        const auto* score = hearing ? &hearing->results()[i] : nullptr;
        const bool detected = score && score->detected(hearing->frequencyCount());
        if (detected) highest = frequency.hz;
        canvas.stroke(787, y, 1116, y, colors.line);
        canvas.label(frequencyLabel(frequency.hz), rect(787, y + 1, 76, 14), Font::Small,
                     detected ? colors.accent : colors.textColor);
        canvas.label(ageBandLabel(frequency), rect(864, y + 1, 76, 14), Font::Small, colors.muted);
        const auto fraction = [](unsigned count, unsigned total) {
            return total ? std::to_wstring(count) + L"/" + std::to_wstring(total) : std::wstring(L"—");
        };
        canvas.label(score ? fraction(score->accuracy.correct, score->accuracy.total) : L"—", rect(939, y + 1, 62, 14),
                     Font::Small, colors.textColor, DT_CENTER);
        canvas.label(score ? fraction(score->falseAlarms, score->silentTrials) : L"—", rect(1001, y + 1, 60, 14),
                     Font::Small, colors.textColor, DT_CENTER);
        const auto pArea = rect(1053, y + 1, 63, 14);
        if (score && score->accuracy.total) {
            const double p = score->accuracy.adjustedP(hearing->frequencyCount());
            const auto evidence = evidenceLevel(p);
            const bool aboveChance = p < evidenceThreshold;
            canvas.label(locale.pValue(p), pArea, Font::Small, aboveChance ? colors.accent : colors.textColor, DT_RIGHT);
            canvas.label(locale.evidenceLabel(evidence), rect(936, y + 14, 180, 13), Font::Small,
                         aboveChance ? colors.accent : colors.muted, DT_RIGHT);
        } else {
            canvas.label(L"—", pArea, Font::Small, colors.muted, DT_RIGHT);
        }
        y += 27;
    }
    canvas.stroke(787, y, 1116, y, colors.line);
    if (hearing && hearing->answers()) {
        const auto summary = highest ? locale.format(Text::HearingDetected, frequencyLabel(highest)) : std::wstring(t(Text::HearingNoDetection));
        canvas.label(summary, rect(787, y + 3, 330, 22), Font::Bold, highest ? colors.accent : colors.muted);
        y += 23;
    }
    canvas.paragraph(t(Text::HearingPHelp), rect(787, y + 4, 330, 40), Font::Small);
    if (hearingActive) {
        if (settings.restartOnFinish) {
            button(canvas, Finish, rect(787, 615, 330, 32),
                   t(hearing->complete() ? Text::RestartSession : Text::FinishAndRestart), Style::Quiet);
        }
        if (!hearing->complete()) {
            const int backY = settings.restartOnFinish ? 647 : 623;
            iconButton(canvas, BackToSetup, rect(787, backY, 330, 32), ActionIcon::Back, t(Text::BackToSetup), Style::Quiet);
        }
    }
}

void App::sample(Canvas& canvas, int side, RECT area) {
    const int id = SelectA + side;
    const bool enabled = audio != nullptr;
    const bool on = enabled && side == selected;
    const bool hot = enabled && PtInRect(&area, pointer);
    const COLORREF border = focused == id ? colors.textColor : on ? colors.selectedBorder : colors.line;
    canvas.box(area, on ? colors.selected : hot ? colors.hovered : colors.raised, border, 12);
    if (enabled) hits.push_back({id, area});
    canvas.label(std::wstring(1, sideName(side)), rect(area.left + 18, area.top + 10, 86, 60), Font::Sample,
                 on ? colors.selectedText : enabled ? colors.textColor : colors.muted);
    canvas.keycap(keyName(settings.keys[HearA + side], locale), area.right - 14, area.top + 16, on, border);
    std::wstring label(t(side == 2 ? Text::UnknownSample : Text::ReferenceSample));
    std::wstring_view scenario;
    const auto& trial = session->trial;
    if (side == 2 && trial.response >= 0) {
        label = L"= ";
        label += sideName(trial.match);
    } else if (session->practice || trial.response >= 0) {
        const auto& profile = profiles[trial.profile];
        if (trial.source(side) == 0) {
            label = t(Text::LosslessSource);
        } else {
            label = std::wstring(codecName(profile.codec)) + L"  ·  " + profileLabel(profile);
            scenario = scenarioLabel(profile);
        }
    }
    const auto sampleInk = on ? colors.selectedText : colors.muted;
    const int labelWidth = area.right - area.left - 32;
    canvas.label(label, rect(area.left + 19, area.top + (scenario.empty() ? 73 : 67), labelWidth, 20), Font::Small, sampleInk);
    if (!scenario.empty()) canvas.label(scenario, rect(area.left + 19, area.top + 86, labelWidth, 18), Font::Small, sampleInk);
    if (trial.response >= 0) {
        const bool correct = side == trial.answer(session->mode);
        if (correct || side == trial.response) canvas.answerMark(rect(area.right - 46, area.top + 44, 32, 32), correct);
    }
}

void App::transport(Canvas& canvas, Player::State state) {
    canvas.box(rect(66, 388, 652, 137), colors.raised, colors.line);
    const bool ready = audio != nullptr;
    const auto frameCount = ready ? audio->frames() : 0;
    constexpr int timelineWidth = timelineEnd - timelineStart;
    constexpr int waveformTop = seekArea.top + 2;
    constexpr int waveformCenter = seekArea.top + 22;
    constexpr int progressY = seekArea.bottom - 5;
    const auto positionX = [&](std::size_t frame) {
        return timelineStart + (frameCount ? static_cast<int>(static_cast<double>(frame) * timelineWidth / frameCount) : 0);
    };
    const auto preview = ready && pressed == Seek ? draggedLoop(dragCurrentX) : std::nullopt;
    const auto range = preview ? preview : state.loop;
    const int loopLeft = range ? positionX(range->start) : 0;
    const int loopRight = range ? std::max(loopLeft + 1, positionX(range->end)) : 0;
    if (range) canvas.box(rect(loopLeft, waveformTop, loopRight - loopLeft, progressY - waveformTop + 3), colors.selected, colors.selected, 1);
    const int playhead = positionX(state.position);
    for (std::size_t i = 0; i < PreparedAudio::overviewSize; ++i) {
        const int x = timelineStart + 2 + static_cast<int>((timelineWidth - 4) * i / PreparedAudio::overviewSize);
        const int amplitude = ready ? 2 + static_cast<int>(17 * std::sqrt(audio->overview[i])) : 2;
        const bool inside = range && x >= loopLeft && x <= loopRight;
        const COLORREF waveform = inside ? (x <= playhead ? colors.selectedText : colors.clipWaveform) :
            ready && !range && x <= playhead ? colors.accent : colors.waveform;
        canvas.stroke(x, waveformCenter - amplitude, x, waveformCenter + amplitude + 1, waveform);
        canvas.stroke(x + 1, waveformCenter - amplitude, x + 1, waveformCenter + amplitude + 1, waveform);
    }
    canvas.box(rect(timelineStart, progressY - 1, timelineWidth + 1, 3), colors.line, colors.line, 1);
    if (ready) {
        hits.push_back({Seek, seekArea});
        if (range) {
            canvas.stroke(loopLeft, waveformTop, loopLeft, progressY + 3, colors.accent);
            canvas.stroke(loopRight, waveformTop, loopRight, progressY + 3, colors.accent);
        } else if (loopStart) {
            const int x = positionX(*loopStart);
            canvas.stroke(x, waveformTop, x, progressY + 3, colors.accent);
        }
        const bool insideLoop = range && playhead >= loopLeft && playhead < loopRight;
        const auto playheadColor = insideLoop ? colors.selectedText : colors.accent;
        const int progressStart = insideLoop ? loopLeft : timelineStart;
        if (playhead > progressStart) {
            canvas.box(rect(progressStart, progressY - 1, playhead - progressStart + 1, 3), playheadColor, playheadColor, 1);
        }
        canvas.stroke(playhead, waveformTop, playhead, progressY + 3, playheadColor);
        if (focused == Seek) canvas.stroke(timelineStart, seekArea.bottom, timelineEnd + 1, seekArea.bottom, colors.textColor);
    }
    canvas.label(clockText(state.position, player.sampleRate()), rect(82, 452, 69, 20), Font::Mono, colors.muted);
    canvas.label(clockText(frameCount, player.sampleRate()), rect(633, 452, 69, 20), Font::Mono, colors.muted, DT_RIGHT);
    if (ready) {
        const int rate = player.sampleRate();
        const auto loopLabel = range ? locale.format(Text::LoopTimes, clockText(range->start, rate, true), clockText(range->end, rate, true)) :
            loopStart ? locale.format(Text::LoopStartTime, clockText(*loopStart, rate, true)) : std::wstring(t(Text::DragToLoop));
        canvas.label(loopLabel, rect(151, 452, 482, 20), Font::Small, range || loopStart ? colors.accent : colors.muted, DT_CENTER);
    }

    button(canvas, OpenWaveforms, rect(82, 475, 200, 40), t(Text::ViewWaveforms), Style::Quiet,
           ready && canCompareWaveforms(), Font::Small);

    struct PlaybackButton {
        Control id;
        RECT area;
        TransportIcon icon;
        Text description;
    };
    const PlaybackButton controls[] {
        {Rewind, rect(306, 475, 48, 40), TransportIcon::Rewind, Text::SeekBack},
        {PlayPause, rect(368, 473, 48, 44), state.playing ? TransportIcon::Pause : TransportIcon::Play,
            state.playing ? Text::Pause : Text::Play},
        {FastForward, rect(430, 475, 48, 40), TransportIcon::FastForward, Text::SeekForward},
    };
    const PlaybackButton* hoveredControl = nullptr;
    const PlaybackButton* focusedControl = nullptr;
    for (const auto& control : controls) {
        const auto style = control.id == PlayPause ? Style::Primary : Style::Flat;
        const auto ink = buttonFace(canvas, control.id, control.area, style, ready);
        canvas.transportIcon(control.icon, control.area, ink);
        if (ready && PtInRect(&control.area, pointer)) hoveredControl = &control;
        if (ready && focused == control.id) focusedControl = &control;
    }
    if (const auto* hint = hoveredControl ? hoveredControl : focusedControl) {
        canvas.label(t(hint->description), rect(490, 475, 212, 40), Font::Small, colors.muted);
    }

    button(canvas, MarkLoop, rect(66, 532, 224, 31), t(loopStart ? Text::SetLoopEnd : Text::SetLoopStart),
           loopStart ? Style::Selected : Style::Quiet, ready);
    button(canvas, ClearLoop, rect(298, 532, 132, 31), t(Text::ClearLoop), Style::Quiet, ready && (state.loop || loopStart));
}

void App::openWaveformWindow() {
    if (!active || !audio || !canCompareWaveforms()) return;
    if (waveformWindow) {
        if (IsIconic(waveformWindow)) ShowWindow(waveformWindow, SW_RESTORE);
        SetForegroundWindow(waveformWindow);
        return;
    }
    const auto frames = audio->frames();
    waveformViewStart = clip ? clip->start : 0;
    waveformViewEnd = clip ? clip->end : frames;
    if (waveformViewStart >= waveformViewEnd || waveformViewEnd > frames) {
        waveformViewStart = 0;
        waveformViewEnd = frames;
    }
    const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(window, GWLP_HINSTANCE));
    static constexpr wchar_t className[] = L"GoldenEarWaveformWindow";
    WNDCLASSEXW windowClass {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = waveformProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON));
    windowClass.hIconSm = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICONSM));
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    windowClass.lpszClassName = className;
    RegisterClassExW(&windowClass);
    waveformWindow = CreateWindowExW(0, className, std::wstring(t(Text::WaveformWindowTitle)).c_str(),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 980, 620,
        window, nullptr, instance, this);
    if (!waveformWindow) return;
    updateAppearance();
    ShowWindow(waveformWindow, SW_SHOWNORMAL);
    UpdateWindow(waveformWindow);
    SetForegroundWindow(waveformWindow);
}

void App::closeWaveformWindow() {
    if (waveformWindow) DestroyWindow(waveformWindow);
}

RECT App::waveformThumb(const WaveformLayout& layout) const {
    const auto frames = audio->frames();
    const auto span = waveformViewEnd - waveformViewStart;
    const int width = layout.scrollWidth();
    const int thumbWidth = static_cast<int>(std::clamp<std::uint64_t>(
        static_cast<std::uint64_t>(width) * span / frames, std::min(36, width), width));
    const auto scrollable = frames - span;
    const int offset = scrollable ? static_cast<int>(
        static_cast<std::uint64_t>(width - thumbWidth) * waveformViewStart / scrollable) : 0;
    return rect(layout.scrollbar.left + offset, layout.scrollbar.top, thumbWidth, layout.scrollbar.bottom - layout.scrollbar.top);
}

void App::setWaveformView(std::size_t start, std::size_t span) {
    if (!audio || !audio->frames()) return;
    const auto frames = audio->frames();
    span = std::clamp(span, std::size_t {1}, frames);
    start = std::min(start, frames - span);
    if (start == waveformViewStart && start + span == waveformViewEnd) return;
    waveformViewStart = start;
    waveformViewEnd = start + span;
    InvalidateRect(waveformWindow, nullptr, FALSE);
}

void App::zoomWaveform(bool zoomIn) {
    if (!audio || waveformViewEnd <= waveformViewStart) return;
    const auto frames = audio->frames();
    const auto span = waveformViewEnd - waveformViewStart;
    const auto center = waveformViewStart + span / 2;
    const auto nextSpan = zoomIn ? std::max<std::size_t>(1, span / 2) : span + std::min(span, frames - span);
    setWaveformView(center - std::min(center, nextSpan / 2), nextSpan);
}

void App::panWaveform(int x, const WaveformLayout& layout) {
    if (!audio || waveformViewEnd <= waveformViewStart) return;
    const auto span = waveformViewEnd - waveformViewStart;
    const auto available = static_cast<long long>(audio->frames() - span);
    if (!available) return;
    const auto delta = static_cast<long long>(x) - waveformDragX;
    auto start = static_cast<long long>(waveformDragFrame);
    if (waveformPressed == WaveformControl::Plot) {
        start -= delta * static_cast<long long>(span) / layout.plotWidth();
    } else {
        const auto thumb = waveformThumb(layout);
        const int travel = layout.scrollWidth() - (thumb.right - thumb.left);
        if (travel <= 0) return;
        start += delta * available / travel;
    }
    setWaveformView(static_cast<std::size_t>(std::clamp(start, 0LL, available)), span);
}

void App::paintWaveformWindow() {
    PAINTSTRUCT paintInfo {};
    const auto target = BeginPaint(waveformWindow, &paintInfo);
    RECT client {};
    GetClientRect(waveformWindow, &client);
    const auto memory = CreateCompatibleDC(target);
    const auto bitmap = memory ? CreateCompatibleBitmap(target, client.right, client.bottom) : nullptr;
    const auto dc = bitmap ? memory : target;
    const auto previousBitmap = bitmap ? SelectObject(memory, bitmap) : nullptr;
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCBrushColor(dc, colors.background);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    Canvas canvas(dc, fonts, colors);
    const WaveformLayout layout(waveformWindow);
    const auto span = waveformViewEnd - waveformViewStart;
    const bool ready = audio && span > 0;
    const bool zoomed = ready && span < audio->frames();
    const auto buttonFace = [&](RECT area, WaveformControl control, bool enabled) {
        const auto fill = enabled && waveformPressed == control ? colors.selected : colors.surface;
        canvas.box(area, fill, colors.line, 10);
        return std::pair {fill, enabled ? colors.textColor : colors.disabled};
    };
    const auto magnifier = [&](RECT area, WaveformControl control, bool plus, bool enabled) {
        const auto [fill, ink] = buttonFace(area, control, enabled);
        const int x = (area.left + area.right) / 2 - 2;
        const int y = (area.top + area.bottom) / 2 - 2;
        canvas.ellipse(rect(x - 7, y - 7, 14, 14), fill, ink);
        canvas.stroke(x + 5, y + 5, x + 10, y + 10, ink);
        canvas.stroke(x - 3, y, x + 4, y, ink);
        if (plus) canvas.stroke(x, y - 3, x, y + 4, ink);
    };
    magnifier(layout.zoomIn, WaveformControl::ZoomIn, true, ready && span > 1);
    magnifier(layout.zoomOut, WaveformControl::ZoomOut, false, zoomed);
    const auto reset = buttonFace(layout.wholeTrack, WaveformControl::WholeTrack, zoomed);
    canvas.label(t(Text::WholeTrack), layout.wholeTrack, Font::Small, reset.second, DT_CENTER);
    if (ready) {
        const auto rate = player.sampleRate();
        const auto timeLabel = clockText(waveformViewStart, rate, true) + L"  –  " + clockText(waveformViewEnd, rate, true);
        canvas.label(timeLabel, rect(248, 12, std::max(1L, client.right - 264), 34), Font::Mono, colors.muted, DT_RIGHT);

        const int width = layout.plotWidth();
        const int left = layout.plot.left + layout.plotInset;
        const int right = left + width;
        const int rowHeight = (layout.plot.bottom - layout.plot.top - layout.laneGap) / 2;
        const auto frameAt = [&](int x) {
            return waveformViewStart + static_cast<std::uint64_t>(span) * x / width;
        };
        const auto xAt = [&](std::size_t frame) {
            return left + static_cast<int>(static_cast<std::uint64_t>(frame - waveformViewStart) * (width - 1) / span);
        };

        std::vector<std::array<WaveformPeak, 2>> peaks(static_cast<std::size_t>(width));
        const int sources[] {session->trial.source(0), session->trial.source(1)};
        float sharedPeak = 0;
        for (int x = 0; x < width; ++x) {
            const auto begin = static_cast<std::size_t>(frameAt(x));
            const auto end = std::max(begin + 1, static_cast<std::size_t>(frameAt(x + 1)));
            for (int side = 0; side < 2; ++side) {
                const auto peak = audio->waveformPeak(sources[side], begin, end);
                peaks[x][side] = peak;
                sharedPeak = std::max({sharedPeak, -peak.low, peak.high});
            }
        }
        const double scale = sharedPeak > 0 ? (rowHeight / 2 - 9) / static_cast<double>(sharedPeak) : 0;
        const auto state = player.state();
        const auto guides = blendColor(colors.line, colors.surface, 48);
        const auto overlayInk = blendColor(colors.accent, colors.surface, 50);
        for (int side = 0; side < 2; ++side) {
            const int top = layout.plot.top + side * (rowHeight + layout.laneGap);
            const int center = top + rowHeight / 2;
            canvas.box(rect(layout.plot.left, top, layout.plot.right - layout.plot.left, rowHeight),
                       colors.surface, colors.line, 12);
            for (int tick = 1; tick < 4; ++tick) {
                const int x = left + width * tick / 4;
                canvas.stroke(x, top + 10, x, top + rowHeight - 10, guides);
            }
            canvas.stroke(left, center, right, center, colors.line);
            for (int x = 0; x < width; ++x) {
                const auto& peak = peaks[x][side];
                const int high = static_cast<int>(std::lround(peak.high * scale));
                const int low = static_cast<int>(std::lround(peak.low * scale));
                canvas.stroke(left + x, center - high, left + x, center - low + 1, colors.waveform);
            }
            const auto mark = [&](std::size_t frame, COLORREF ink) {
                if (frame < waveformViewStart || frame > waveformViewEnd) return;
                const int x = xAt(frame);
                canvas.stroke(x, top + 8, x, top + rowHeight - 8, ink);
            };
            if (state.loop) {
                mark(state.loop->start, colors.clipWaveform);
                mark(state.loop->end, colors.clipWaveform);
            }
            mark(state.position, colors.accent);
            canvas.label(std::wstring(1, sideName(side)), rect(left + 4, top + 4, 40, 42), Font::Hero, overlayInk);
        }

        const auto rail = layout.scrollbar;
        canvas.box({rail.left, rail.top + 5, rail.right, rail.bottom - 5}, colors.line, colors.line, 8);
        const auto thumb = waveformThumb(layout);
        const auto fill = waveformPressed == WaveformControl::Scrollbar ? colors.accent : colors.selectedBorder;
        canvas.box({thumb.left, thumb.top + 3, thumb.right, thumb.bottom - 3},
                   zoomed ? fill : colors.line, zoomed ? colors.muted : colors.line, 10);
    }
    if (bitmap) {
        BitBlt(target, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, previousBitmap);
        DeleteObject(bitmap);
    }
    if (memory) DeleteDC(memory);
    EndPaint(waveformWindow, &paintInfo);
}

LRESULT CALLBACK App::waveformProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->waveformWindow = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    return app ? app->waveformMessage(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
}

LRESULT App::waveformMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    const auto current = waveformWindow;
    const auto span = waveformViewEnd - waveformViewStart;
    const auto frames = audio ? audio->frames() : 0;
    const bool canPan = span > 0 && span < frames;
    switch (message) {
    case WM_PAINT: paintWaveformWindow(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: InvalidateRect(current, nullptr, FALSE); return 0;
    case WM_GETMINMAXINFO: {
        const auto limits = reinterpret_cast<MINMAXINFO*>(lParam);
        limits->ptMinTrackSize = {460, 300};
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && canPan) {
            POINT point {};
            GetCursorPos(&point);
            ScreenToClient(current, &point);
            const auto control = WaveformLayout(current).controlAt(point);
            if (waveformPressed == WaveformControl::Plot || waveformPressed == WaveformControl::Scrollbar) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            if (control == WaveformControl::Plot || control == WaveformControl::Scrollbar) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_MOUSEWHEEL:
        if (waveformPressed == WaveformControl::None) {
            waveformWheelDelta += GET_WHEEL_DELTA_WPARAM(wParam);
            while (std::abs(waveformWheelDelta) >= WHEEL_DELTA) {
                const bool zoomIn = waveformWheelDelta > 0;
                zoomWaveform(zoomIn);
                waveformWheelDelta += zoomIn ? -WHEEL_DELTA : WHEEL_DELTA;
            }
        }
        return 0;
    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE) { closeWaveformWindow(); return 0; }
        if (waveformPressed != WaveformControl::None) return 0;
        const auto step = std::max<std::size_t>(1, span / 20);
        switch (wParam) {
        case VK_OEM_PLUS: case VK_ADD: zoomWaveform(true); return 0;
        case VK_OEM_MINUS: case VK_SUBTRACT: zoomWaveform(false); return 0;
        case VK_LEFT: setWaveformView(waveformViewStart - std::min(step, waveformViewStart), span); return 0;
        case VK_RIGHT: setWaveformView(waveformViewStart + step, span); return 0;
        case VK_PRIOR: setWaveformView(waveformViewStart - std::min(span, waveformViewStart), span); return 0;
        case VK_NEXT: setWaveformView(waveformViewEnd, span); return 0;
        case VK_HOME: setWaveformView(0, span); return 0;
        case VK_END: setWaveformView(frames, span); return 0;
        }
        break;
    }
    case WM_CLOSE: closeWaveformWindow(); return 0;
    case WM_LBUTTONDOWN: {
        if (!span || !frames) return 0;
        const WaveformLayout layout(current);
        const POINT point {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto control = layout.controlAt(point);
        if (control == WaveformControl::None ||
            (!canPan && control != WaveformControl::ZoomIn) ||
            (control == WaveformControl::ZoomIn && span == 1)) return 0;
        if (control == WaveformControl::Scrollbar) {
            const auto thumb = waveformThumb(layout);
            if (point.x < thumb.left) {
                setWaveformView(waveformViewStart - std::min(span, waveformViewStart), span);
                return 0;
            }
            if (point.x >= thumb.right) {
                setWaveformView(waveformViewEnd, span);
                return 0;
            }
        }
        SetFocus(current);
        SetCapture(current);
        waveformPressed = control;
        waveformDragX = point.x;
        waveformDragFrame = waveformViewStart;
        InvalidateRect(current, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (waveformPressed == WaveformControl::Plot || waveformPressed == WaveformControl::Scrollbar) {
            panWaveform(GET_X_LPARAM(lParam), WaveformLayout(current));
        }
        return 0;
    case WM_LBUTTONUP: {
        if (waveformPressed == WaveformControl::None) return 0;
        const WaveformLayout layout(current);
        const POINT point {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto pressed = waveformPressed;
        if (pressed == WaveformControl::Plot || pressed == WaveformControl::Scrollbar) panWaveform(point.x, layout);
        waveformPressed = WaveformControl::None;
        if (GetCapture() == current) ReleaseCapture();
        if (layout.controlAt(point) == pressed) {
            if (pressed == WaveformControl::ZoomIn) zoomWaveform(true);
            if (pressed == WaveformControl::ZoomOut) zoomWaveform(false);
            if (pressed == WaveformControl::WholeTrack) setWaveformView(0, frames);
        }
        InvalidateRect(current, nullptr, FALSE);
        return 0;
    }
    case WM_CANCELMODE:
        if (GetCapture() == current) ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        waveformPressed = WaveformControl::None;
        InvalidateRect(current, nullptr, FALSE);
        return 0;
    case WM_NCDESTROY:
        waveformWindow = nullptr;
        waveformPressed = WaveformControl::None;
        waveformWheelDelta = 0;
        break;
    }
    return DefWindowProcW(current, message, wParam, lParam);
}

void App::listening(Canvas& canvas) {
    const auto& s = *session;
    const auto& trial = s.trial;
    auto meta = locale.format(Text::Trial, s.answered + s.skipped + s.replaced + (trial.response < 0 ? 1 : 0));
    meta.append(L"  /  ").append(t(modeNames[static_cast<std::size_t>(s.mode)]));
    if (s.practice) meta.append(L"  /  ").append(t(Text::PracticeMode));
    constexpr int metaWidth = 389;
    const auto metaFont = canvas.textWidth(meta, Font::Mono) <= metaWidth ? Font::Mono : Font::Small;
    canvas.label(meta, rect(66, 131, metaWidth, 24), metaFont, colors.accent);
    const bool canChangeTrack = s.trackCount > 1 && !s.complete();
    button(canvas, ChooseTrack, rect(465, 127, 105, 31), t(Text::ChooseTrack), Style::Quiet, canChangeTrack, Font::Small);
    iconButton(canvas, RandomTrack, rect(578, 127, 140, 31), ActionIcon::Shuffle, t(Text::RandomTrack),
               Style::Quiet, canChangeTrack, Font::Small);
    canvas.label(trackTitle(trial.track), rect(64, 156, 654, 52), Font::Hero);

    if (audio) {
        const auto label = locale.format(Text::PlaybackFormat, locale.sampleRate(player.sampleRate()));
        canvas.label(label, rect(66, 212, 418, 27), Font::Small, colors.muted);
    } else if (error) {
        std::wstring message(t(audioMessage(error.issue)));
        if (!error.detail.empty()) message.append(L" ").append(error.detail);
        canvas.paragraph(message, rect(66, 207, 650, 58), Font::Small, colors.errorColor);
    } else {
        canvas.label(t(Text::Preparing), rect(66, 212, 650, 27), Font::Body, colors.muted);
    }

    const int sides = s.mode == Mode::Abx ? 3 : 2;
    const int sampleWidth = sides == 3 ? 210 : 320;
    for (int side = 0; side < sides; ++side) sample(canvas, side, rect(66 + side * (sampleWidth + 11), 267, sampleWidth, 109));
    transport(canvas, player.state());
    canvas.stroke(66, 571, 718, 571, colors.line);

    if (trial.response >= 0) {
        const bool correct = trial.response == trial.answer(s.mode);
        std::wstring headline(t(correct ? Text::Correct : Text::Incorrect));
        headline += L' ';
        headline += s.mode == Mode::Abx ? locale.format(Text::AbxAnswer, sideName(trial.match), sideName(trial.lossless)) :
            locale.format(Text::IdentifyAnswer, sideName(trial.lossless));
        canvas.label(headline, rect(66, 579, 648, 31), Font::Bold, correct ? colors.successColor : colors.errorColor);
        if (s.complete()) {
            iconButton(canvas, BackToSetup, rect(506, 620, 212, 43), ActionIcon::Back, t(Text::BackToSetup), Style::Primary);
        } else {
            iconButton(canvas, Next, rect(506, 620, 212, 43), ActionIcon::Next, t(Text::NextTrial), Style::Primary,
                       !preparation.joinable());
        }
        return;
    }

    canvas.label(t(s.mode == Mode::Abx ? Text::AbxQuestion : Text::IdentifyQuestion), rect(66, 579, 398, 28), Font::Bold);
    const bool idle = !preparation.joinable();
    if (error) {
        button(canvas, Retry, rect(66, 617, 285, 45), t(Text::Retry), Style::Primary, idle);
    } else {
        const bool enabled = audio != nullptr;
        for (int side = 0; side < 2; ++side) {
            const int id = SubmitA + side;
            const auto area = rect(66 + 147 * side, 617, 138, 45);
            const auto ink = buttonFace(canvas, id, area, Style::Normal, enabled);
            canvas.label(std::wstring(1, sideName(side)), rect(area.left + 18, area.top, 24, 45), Font::Bold, ink);
            const auto border = enabled && focused == id ? colors.textColor : colors.line;
            canvas.keycap(keyName(settings.keys[AnswerA + side], locale), area.right - 14, area.top + 10, false, border);
        }
    }
    button(canvas, Skip, rect(618, 617, 100, 45), t(Text::Skip), Style::Quiet, idle);
}

void App::library(Canvas& canvas) {
    const bool canChooseTrack = !hearingActive && (!active || !session->complete());
    const auto currentTrack = active ? std::optional(session->trial.track) : firstTrackIndex();
    const int chooseX = active ? 603 : 483;
    const int titleWidth = chooseX - 76;
    canvas.label(t(Text::Library), rect(65, 128, 640, 47), Font::Hero);
    canvas.label(t(canChooseTrack ? Text::ChooseTrackHelp : Text::SourceFormats), rect(66, 182, 648, 24), Font::Body, colors.muted);
    canvas.stroke(66, 224, 718, 224, colors.line);
    const auto count = trackCount();
    const auto bundledCount = bundledTrackCount();
    if (!count) {
        canvas.label(t(Text::EmptyLibrary), rect(66, 253, 636, 35), Font::Body, colors.muted);
    }
    const auto first = page * pageSize;
    const auto end = std::min(count, first + pageSize);
    for (std::size_t i = first; i < end; ++i) {
        const int y = 230 + static_cast<int>(i - first) * 42;
        if (i < bundledCount) {
            const auto& track = bundledTracks[i];
            canvas.label(track.title, rect(66, y + 2, titleWidth, 22), Font::Bold);
            canvas.label(track.performer, rect(66, y + 22, titleWidth, 17), Font::Small, colors.muted);
            if (!active) canvas.label(t(Text::BundledTrack), rect(603, y + 4, 115, 31), Font::Small, colors.muted, DT_RIGHT);
        } else {
            const auto& path = settings.tracks[i - bundledCount];
            canvas.label(path.filename().wstring(), rect(66, y + 2, titleWidth, 22), Font::Bold);
            canvas.label(path.parent_path().wstring(), rect(66, y + 22, titleWidth, 17), Font::Small, colors.muted);
            if (!active) button(canvas, RemoveBase + static_cast<int>(i - first), rect(603, y + 4, 115, 31), t(Text::Remove), Style::Quiet);
        }
        if ((active || canChooseTrack) && currentTrack == i) {
            canvas.label(t(active ? Text::CurrentTrack : Text::TestTrack), rect(chooseX, y + 4, 115, 31),
                         Font::Small, colors.accent, DT_RIGHT);
        } else if (canChooseTrack) {
            button(canvas, PickTrackBase + static_cast<int>(i - first), rect(chooseX, y + 4, 115, 31),
                   t(Text::Choose), Style::Quiet);
        }
        canvas.stroke(66, y + 41, 718, y + 41, colors.line);
    }
    if (count > pageSize) {
        button(canvas, PreviousPage, rect(66, 575, 100, 33), t(Text::PreviousPage), Style::Quiet, page > 0);
        button(canvas, NextPage, rect(175, 575, 100, 33), t(Text::NextPage), Style::Quiet, end < count);
        canvas.label(locale.format(Text::PageRange, first + 1, end, count), rect(288, 575, 158, 33), Font::Small, colors.muted);
    }
    if (!active && !bundledTracks.empty()) {
        choice(canvas, {ToggleBundled, rect(66, 611, 310, 42), ControlRole::Checkbox, settings.includeBundled},
               t(Text::ShowBundledTracks));
    }
    if (!active) iconButton(canvas, Import, rect(528, 611, 190, 42), ActionIcon::Import, t(Text::ImportTracks), Style::Primary);
}

void App::preferences(Canvas& canvas) {
    canvas.label(t(Text::Preferences), rect(65, 128, 640, 47), Font::Hero);
    canvas.stroke(66, 227, 718, 227, colors.line);
    constexpr int tabCount = static_cast<int>(preferencePages.size());
    constexpr int tabGap = 8;
    constexpr int tabStep = (652 + tabGap) / tabCount;
    for (int i = 0; i < tabCount; ++i) {
        const int id = PreferenceBase + i;
        const auto area = rect(66 + i * tabStep, 187, tabStep - tabGap, 40);
        const bool open = static_cast<int>(preferencePage) == i;
        const bool hot = PtInRect(&area, pointer);
        const auto fill = hot ? colors.raised : colors.surface;
        if (hot || focused == id) canvas.box(area, fill, focused == id ? colors.accent : fill, 8);
        hits.push_back({id, area});
        canvas.label(t(preferencePages[i]), area, Font::Bold, open ? colors.accent : colors.textColor, DT_CENTER);
        if (open) canvas.box(rect(area.left + 12, area.bottom - 2, area.right - area.left - 24, 3), colors.accent, colors.accent, 1);
    }
    switch (preferencePage) {
    case PreferencePage::Appearance: appearance(canvas); break;
    case PreferencePage::Language: languages(canvas); break;
    case PreferencePage::Shortcuts: shortcuts(canvas); break;
    case PreferencePage::Session: sessionOptions(canvas); break;
    case PreferencePage::Audio: audioSettings(canvas); break;
    case PreferencePage::About: about(canvas); break;
    }
}

void App::audioSettings(Canvas& canvas) {
    const bool automatic = settings.ffmpeg.empty();
    const bool ready = !preparation.joinable();
    canvas.label(t(Text::FfmpegExecutable), rect(66, 254, 652, 28), Font::Bold);
    canvas.box(rect(66, 295, 652, 39), colors.surface, colors.line, 8);
    const std::wstring_view path = automatic ? t(Text::FfmpegAutomatic) : std::wstring_view(settings.ffmpeg.native());
    canvas.label(path, rect(79, 295, 626, 39), Font::Body, automatic ? colors.muted : colors.textColor);
    button(canvas, ChooseFfmpeg, rect(66, 347, 208, 42), t(Text::BrowseFfmpeg), Style::Normal, ready);
    button(canvas, ResetFfmpeg, rect(284, 347, 213, 42), t(Text::UseAutomaticFfmpeg), Style::Quiet, ready && !automatic);
    canvas.paragraph(t(Text::FfmpegAutomaticHelp), rect(66, 408, 652, 48), Font::Small);
}

void App::about(Canvas& canvas) {
    canvas.icon(headerIcon ? headerIcon : reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON)), rect(66, 263, 64, 64));
    canvas.label(L"Golden Ear", rect(146, 262, 572, 39), Font::Title);
    canvas.label(locale.format(Text::AboutVersion, std::wstring_view(GOLDEN_EAR_VERSION)),
                 rect(147, 301, 571, 25), Font::Body, colors.muted);
    canvas.paragraph(t(Text::AboutDescription), rect(66, 352, 652, 50), Font::Body, colors.textColor);
    canvas.stroke(66, 419, 718, 419, colors.line);
    canvas.paragraph(t(Text::AboutAudio), rect(66, 444, 652, 48), Font::Body);
    iconButton(canvas, OpenProject, rect(66, 507, 212, 42), ActionIcon::OpenLink, t(Text::GitHubProject), Style::Quiet);
    iconButton(canvas, OpenReleases, rect(286, 507, 212, 42), ActionIcon::OpenLink, t(Text::GitHubReleases), Style::Quiet);
    iconButton(canvas, OpenTrackCredits, rect(506, 507, 212, 42), ActionIcon::OpenLink, t(Text::TrackCredits), Style::Quiet);
}

void App::openLink(const wchar_t* url) {
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", url, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
        status = t(Text::OpenLinkError);
    }
}

void App::sessionOptions(Canvas& canvas) {
    choice(canvas, {RestartOnFinishOption, rect(66, 263, 652, 59), ControlRole::Checkbox, settings.restartOnFinish},
           t(Text::RestartOnFinish), t(Text::RestartOnFinishHelp));
    canvas.stroke(66, 331, 718, 331, colors.line);
    choice(canvas, {ShuffleTracksOption, rect(66, 343, 652, 59), ControlRole::Checkbox, settings.shuffleTracks},
           t(Text::ShuffleTracks), t(Text::ShuffleTracksHelp));
    canvas.stroke(66, 411, 718, 411, colors.line);
    canvas.label(t(Text::AudioCacheLimit), rect(75, 427, 315, 35), Font::Bold);
    drawNumberInput(canvas, CacheLimitEdit, cacheLimitArea, draftCacheLimitMiB.has_value());
    button(canvas, ApplyCacheLimit, rect(602, 427, 116, 35), t(Text::ApplyCacheLimit), Style::Primary,
           draftCacheLimitMiB && *draftCacheLimitMiB != settings.cacheLimitMiB);
    const auto help = draftCacheLimitMiB ? std::wstring(t(Text::AudioCacheLimitHelp))
                                           : locale.format(Text::AudioCacheLimitInvalid, maxCacheLimitMiB);
    canvas.label(help, rect(75, 465, 643, 25), Font::Small, draftCacheLimitMiB ? colors.muted : colors.errorColor);
    canvas.stroke(66, 499, 718, 499, colors.line);
    canvas.label(t(Text::ClearEncodedAudioCacheHelp), rect(75, 512, 373, 42), Font::Small, colors.muted);
    iconButton(canvas, ClearEncodedAudioCache, rect(466, 512, 252, 42), ActionIcon::Delete, t(Text::ClearEncodedAudioCache), Style::Quiet);
}

void App::appearance(Canvas& canvas) {
    canvas.label(t(Text::AppTheme), rect(66, 254, 648, 28), Font::Bold);
    constexpr std::array themeNames {Text::SystemTheme, Text::LightTheme, Text::DarkTheme};
    for (int i = 0; i < static_cast<int>(themeNames.size()); ++i) {
        choice(canvas, {ThemeBase + i, rect(66 + i * 220, 294, 212, 44), ControlRole::Radio,
                       static_cast<int>(settings.theme) == i, ThemeBase}, t(themeNames[i]));
    }
    canvas.label(t(Text::AppearanceHelp), rect(66, 348, 648, 28), Font::Body, colors.muted);
    canvas.label(t(Text::AccentColor), rect(66, 399, 648, 28), Font::Bold);
    canvas.label(t(Text::AccentColorHelp), rect(66, 429, 648, 24), Font::Small, colors.muted);
    const auto colorButton = rect(66, 461, 222, 42);
    button(canvas, AccentColorButton, colorButton, t(Text::ChooseAccentColor), Style::Quiet);
    canvas.box(rect(colorButton.left + 12, colorButton.top + 9, 24, 24), colors.accent, colors.accent, 5);
    button(canvas, ResetAccentColor, rect(298, 461, 172, 42), t(Text::ResetAccentColor), Style::Quiet,
           settings.accentColor.has_value(), Font::Small);
}

void App::shortcuts(Canvas& canvas) {
    canvas.label(t(Text::ShortcutHelp), rect(66, 254, 648, 24), Font::Body, colors.muted);
    for (int i = 0; i < KeyCount; ++i) {
        const int column = i / 5;
        const int y = 290 + 57 * (i % 5);
        const int x = 66 + 335 * column;
        canvas.stroke(x, y, x + 316, y, colors.line);
        canvas.label(t(shortcutNames[i]), rect(x, y + 7, 200, 44), Font::Body);
        const auto label = capturing == i ? std::wstring(t(Text::PressKey)) : keyName(settings.keys[i], locale);
        button(canvas, KeyBase + i, rect(x + 202, y + 11, 115, 36), label,
               capturing == i ? Style::Selected : Style::Normal);
    }
    button(canvas, ResetKeys, rect(66, 611, 159, 42), t(Text::ResetKeys), Style::Quiet);
}

void App::languages(Canvas& canvas) {
    canvas.label(t(Text::LanguageHelp), rect(66, 254, 648, 24), Font::Body, colors.muted);
    const int autoIndex = static_cast<int>(LanguageSetting::Auto);
    choice(canvas, {LanguageBase + autoIndex, rect(66, 294, 321, 44), ControlRole::Radio,
                   settings.language == LanguageSetting::Auto, LanguageBase},
           locale.format(Text::AutoLanguage, nativeName(systemLanguage)), {},
           systemLanguage == Language::SimplifiedChinese ? Font::Chinese : Font::Bold);
    constexpr std::array manualOptions {LanguageSetting::English, LanguageSetting::SimplifiedChinese, LanguageSetting::Spanish};
    for (std::size_t i = 0; i < manualOptions.size(); ++i) {
        const auto option = manualOptions[i];
        const auto language = resolveLanguage(option);
        choice(canvas, {LanguageBase + static_cast<int>(option), rect(66, 350 + static_cast<int>(i) * 56, 321, 44),
                       ControlRole::Radio, settings.language == option, LanguageBase}, nativeName(language), {},
               language == Language::SimplifiedChinese ? Font::Chinese : Font::Bold);
    }
}

void App::save() {
    if (!settings.save()) status = t(Text::SettingsSaveError);
}

void App::chooseFfmpeg() {
    if (preparation.joinable()) return;
    std::vector<wchar_t> filename(32768);
    auto filter = std::wstring(t(Text::FfmpegFileFilter));
    filter += std::wstring_view(L"\0*.exe\0", 7);
    OPENFILENAMEW dialog {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter = filter.c_str();
    dialog.lpstrFile = filename.data();
    dialog.nMaxFile = static_cast<DWORD>(filename.size());
    dialog.lpstrTitle = t(Text::BrowseFfmpeg).data();
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&dialog)) {
        fs::path executable(filename.data());
        if (CompareStringOrdinal(executable.extension().c_str(), -1, L".exe", -1, TRUE) == CSTR_EQUAL) {
            setFfmpeg(std::move(executable));
        } else {
            status = t(Text::FfmpegFilePickerError);
        }
    } else if (CommDlgExtendedError()) {
        status = t(Text::FfmpegFilePickerError);
    }
}

void App::setFfmpeg(fs::path executable) {
    if (preparation.joinable() || settings.ffmpeg == executable) return;
    nextEncoded.reset();
    encodedAudioCache.clear();
    settings.ffmpeg = std::move(executable);
    save();
    if (active) prepare();
    else prefetchFirstAudio();
    focused = ChooseFfmpeg;
}

void App::importTracks() {
    if (active) return;
    std::vector<wchar_t> filenames(65536);
    OPENFILENAMEW dialog {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    std::wstring filter(t(Text::AudioFileFilter));
    filter += L'\0';
    filter += L"*.flac;*.wav";
    filter += L'\0';
    dialog.lpstrFilter = filter.c_str();
    dialog.lpstrFile = filenames.data();
    dialog.nMaxFile = static_cast<DWORD>(filenames.size());
    dialog.lpstrTitle = t(Text::ImportTitle).data();
    dialog.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) {
        if (CommDlgExtendedError()) status = t(Text::FilePickerError);
        return;
    }
    const auto oldCount = settings.tracks.size();
    const wchar_t* part = filenames.data();
    const fs::path first(part);
    part += wcslen(part) + 1;
    const auto add = [&](const fs::path& path) {
        auto extension = path.extension().wstring();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t ch) { return std::towlower(ch); });
        if (extension != L".flac" && extension != L".wav") return;
        const auto matches = [&](const fs::path& existing) {
            return CompareStringOrdinal(path.c_str(), -1, existing.c_str(), -1, TRUE) == CSTR_EQUAL;
        };
        if (std::any_of(settings.tracks.begin(), settings.tracks.end(), matches)) return;
        if (std::any_of(bundledTracks.begin(), bundledTracks.end(), [&](const auto& track) { return matches(track.path); })) return;
        settings.tracks.push_back(path);
    };
    if (!*part) add(first);
    for (; *part; part += wcslen(part) + 1) add(first / part);
    const auto imported = settings.tracks.size() - oldCount;
    if (imported) {
        firstTrack = settings.tracks[oldCount];
        status = locale.format(imported == 1 ? Text::ImportedOne : Text::ImportedMany, imported);
        save();
        prefetchFirstAudio();
    } else {
        status = t(Text::NoTracksAdded);
    }
}

const fs::path& App::trackPath(std::size_t index) const {
    const auto bundledCount = bundledTrackCount();
    return index < bundledCount ? bundledTracks[index].path : settings.tracks[index - bundledCount];
}

std::wstring App::trackTitle(std::size_t index) const {
    return index < bundledTrackCount() ? std::wstring(bundledTracks[index].title) : trackPath(index).stem().wstring();
}

std::optional<std::size_t> App::firstTrackIndex() const {
    const auto count = trackCount();
    if (!count) return {};
    if (!firstTrack.empty()) {
        for (std::size_t i = 0; i < count; ++i) {
            if (trackPath(i) == firstTrack) return i;
        }
    }
    return 0;
}

std::optional<Session> App::makeCodecSession(std::mt19937_64& generator) const {
    const auto first = firstTrackIndex();
    if (!first) return {};
    std::vector<std::size_t> enabled;
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].codec == settings.codec && (settings.enabled & (1U << i))) enabled.push_back(i);
    }
    if (enabled.empty()) return {};
    return std::optional<Session>(std::in_place, settings.mode, settings.difficulty, std::move(enabled), trackCount(),
                                  generator, settings.practice, settings.shuffleTracks, std::nullopt,
                                  settings.trialsPerLevel, first);
}

void App::start() {
    if (active || hearingActive || playingToneFrames || preparation.joinable()) return;
    restartPending = false;
    if (settings.mode == Mode::HearingRange) {
        if (settings.hearingDifficulty == Difficulty::Ladder && !validHearingLadderCount) return;
        hearing.emplace(settings.hearingDifficulty, settings.hearingEnabled, random, settings.hearingTrialsPerFrequency);
        session.reset();
        hearingError = AudioIssue::None;
        collapseAdvancedSetup();
        hearingActive = true;
        scheduleEncode({});
        layoutNativeControls();
        trialPlayed = false;
        focused = HearingPlay;
        status.clear();
        return;
    }
    if (settings.difficulty == Difficulty::Ladder && !validLadderCount) return;
    auto next = makeCodecSession(random);
    if (!next) return;
    session.emplace(std::move(*next));
    hearing.reset();
    clip.reset();
    collapseAdvancedSetup();
    active = true;
    layoutNativeControls();
    status.clear();
    prepare();
}

void App::advanceTrial(Advance action, bool autoplay, std::optional<std::size_t> track) {
    const auto previous = session->trial;
    session->advance(action, track);
    const auto& trial = session->trial;
    const bool sameTrack = trial.track == previous.track;
    if (!sameTrack) clip.reset();
    bool reuseAudio = false;
    if (sameTrack && trial.profile == previous.profile && audio && audio->sourceWriteTime) {
        std::error_code error;
        const auto modified = fs::last_write_time(trackPath(trial.track), error);
        reuseAudio = !error && modified == *audio->sourceWriteTime;
    }
    prepare(autoplay, reuseAudio);
}

void App::prepare(bool autoplay, bool reuseAudio) {
    if (!active || preparation.joinable()) return;
    closeWaveformWindow();
    error = {};
    loopStart.reset();
    if (pressed == Seek && GetCapture() == window) ReleaseCapture();
    selected = lastAB = 0;
    focused = 0;
    if (!reuseAudio) {
        audio.reset();
        player.load(nullptr, 0);
    }
    const int previousRate = player.sampleRate();
    if (!player.open()) {
        audio.reset();
        error = {AudioIssue::OutputUnavailable, {}};
        return;
    }
    const int rate = player.sampleRate();
    if (audio && rate == previousRate) {
        loadTrialAudio(autoplay);
        return;
    }
    audio.reset();
    if (clip && rate != previousRate) {
        clip->start = static_cast<std::uint64_t>(clip->start) * rate / previousRate;
        clip->end = static_cast<std::uint64_t>(clip->end) * rate / previousRate;
    }
    const auto& trial = session->trial;
    const auto track = trackPath(trial.track);
    const auto profile = profiles[trial.profile];
    playWhenPrepared = autoplay;
    if (nextEncoded && (nextEncoded->track != track || nextEncoded->profile != trial.profile)) nextEncoded->worker.request_stop();
    preparation = std::jthread([this, track, profile, rate, ffmpeg = settings.ffmpeg](std::stop_token stop) {
        auto result = prepareAudio(encodedAudioCache, track, profile, rate, stop, ffmpeg);
        std::scoped_lock lock(resultMutex);
        prepared = std::move(result);
    });
}

void App::loadTrialAudio(bool autoplay) {
    player.load(audio, session->trial.source(selected), clip);
    if (!audio) return;
    if (autoplay) player.toggle();
    prefetchNextAudio();
}

void App::prefetchFirstAudio() {
    if (active || hearingActive || preparation.joinable()) return;
    if (settings.mode == Mode::HearingRange || settings.cacheLimitMiB == 0) {
        scheduleEncode({});
        return;
    }
    // Preview the same draw that Start will make, without advancing the session's generator.
    auto previewRandom = random;
    const auto preview = makeCodecSession(previewRandom);
    scheduleEncode(preview ? std::optional(preview->trial) : std::nullopt);
}

void App::prefetchNextAudio() {
    auto next = session->previewNext();
    if (next && next->track == session->trial.track && next->profile == session->trial.profile) next.reset();
    scheduleEncode(next);
}

void App::scheduleEncode(const std::optional<Trial>& next) {
    try {
        const bool needsEncode = settings.cacheLimitMiB != 0 && next.has_value();
        auto track = needsEncode ? trackPath(next->track) : fs::path {};
        if (nextEncoded) {
            if (needsEncode && nextEncoded->track == track && nextEncoded->profile == next->profile &&
                !nextEncoded->worker.get_stop_token().stop_requested()) return;
            nextEncoded->replaceWhenStopped = needsEncode;
            nextEncoded->worker.request_stop();
            if (nextEncoded->finished.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            nextEncoded.reset();
        }
        if (!needsEncode) return;
        std::promise<void> done;
        auto finished = done.get_future();
        std::jthread worker([this, track, profile = profiles[next->profile],
                             ffmpeg = settings.ffmpeg, done = std::move(done)](std::stop_token stop) mutable {
            prefetchAudio(encodedAudioCache, track, profile, stop, ffmpeg);
            done.set_value();
        });
        nextEncoded.emplace(EncodedPreparation {std::move(track), next->profile, std::move(finished), std::move(worker)});
    } catch (const std::exception&) {
        // The next trial can encode on demand.
    }
}

void App::poll() {
    pollHearingPlayback();
    std::optional<PreparedResult> result;
    {
        std::scoped_lock lock(resultMutex);
        result.swap(prepared);
    }
    if (result) {
        preparation.join();
        const bool autoplay = std::exchange(playWhenPrepared, false);
        if (active && requestedTrack) {
            selectTrack(*requestedTrack);
        } else if (active) {
            audio = std::move(result->audio);
            error = std::move(result->error);
            loadTrialAudio(autoplay);
        } else if (!restartPending) {
            prefetchFirstAudio();
        }
        dirty = true;
    }
    if (nextEncoded && nextEncoded->finished.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const bool replace = nextEncoded->replaceWhenStopped;
        nextEncoded.reset();
        if (replace && active && audio) prefetchNextAudio();
        else if (replace && !restartPending) prefetchFirstAudio();
        dirty = true;
    }
    if (restartPending && !preparation.joinable()) {
        start();
        dirty = true;
    }
    if (active && audio) {
        const auto state = player.state();
        if (state.failed) {
            player.load(nullptr, 0);
            audio.reset();
            loopStart.reset();
            error = {AudioIssue::OutputStopped, {}};
        }
        dirty |= state.playing || wasPlaying || state.failed;
        wasPlaying = state.playing;
    }
    if (dirty) {
        InvalidateRect(window, nullptr, FALSE);
        if (waveformWindow) InvalidateRect(waveformWindow, nullptr, FALSE);
    }
}

void App::finish(bool restart) {
    if (hearingActive) {
        stopHearingPlayback();
        hearingActive = false;
        hearingError = AudioIssue::None;
        panel = Panel::Main;
        focused = 0;
        if (restart) start();
        return;
    }
    if (!active) return;
    closeWaveformWindow();
    firstTrack = trackPath(session->trial.track);
    restartPending = restart;
    requestedTrack.reset();
    if (preparation.joinable()) preparation.request_stop();
    if (nextEncoded) nextEncoded->worker.request_stop();
    player.load(nullptr, 0);
    audio.reset();
    clip.reset();
    loopStart.reset();
    if (pressed == Seek && GetCapture() == window) ReleaseCapture();
    error = {};
    active = false;
    capturing = -1;
    panel = Panel::Main;
    focused = 0;
    if (!restart) prefetchFirstAudio();
}

void App::playHearing(bool reference) {
    if (playingToneFrames || panel != Panel::Main) return;
    if (reference ? active || hearingActive || settings.mode != Mode::HearingRange : !hearingActive || hearing->current().response) return;
    if (!reference) trialPlayed = false;
    hearingError = AudioIssue::None;
    if (!player.open()) {
        hearingError = AudioIssue::OutputUnavailable;
        return;
    }
    const int frequency = reference ? 1000 : hearingFrequencies[hearing->current().frequency].hz;
    const int beeps = reference ? 1 : hearing->current().beeps;
    try {
        const auto clip = prepareHearingBeeps(frequency, player.sampleRate(), beeps);
        if (!clip) {
            hearingError = AudioIssue::OutputUnavailable;
            return;
        }
        playingToneFrames = clip->frames();
        player.load(clip, 1);
        player.toggle();
    } catch (const std::bad_alloc&) {
        hearingError = AudioIssue::Memory;
    }
}

void App::stopHearingPlayback() {
    if (!playingToneFrames) return;
    player.load(nullptr, 0);
    playingToneFrames.reset();
}

void App::pollHearingPlayback() {
    if (!playingToneFrames) return;
    const auto state = player.state();
    if (state.failed) {
        hearingError = AudioIssue::OutputStopped;
    } else if (!state.playing && state.position == *playingToneFrames) {
        trialPlayed = hearingActive;
        if (hearingActive && (focused == HearingPlay || focused == HearingNext)) focused = HearingZero;
    } else {
        return;
    }
    stopHearingPlayback();
    dirty = true;
}

void App::selectTrack(std::size_t index) {
    if (!active) {
        if (index >= trackCount() || hearingActive) return;
        firstTrack = trackPath(index);
        panel = Panel::Main;
        focused = ChooseTrack;
        prefetchFirstAudio();
        return;
    }
    if (session->complete() || index >= session->trackCount || index == session->trial.track) return;
    panel = Panel::Main;
    if (preparation.joinable()) {
        requestedTrack = index;
        preparation.request_stop();
        return;
    }
    requestedTrack.reset();
    advanceTrial(session->trial.response >= 0 ? Advance::Next : Advance::ChangeSong, false, index);
}

void App::choose(int side) {
    if (!active || !audio || (side == 2 && session->mode != Mode::Abx)) return;
    selected = side;
    if (side != 2) lastAB = side;
    player.select(session->trial.source(side));
}

void App::movePlayhead(long long frame) {
    if (!active || !audio) return;
    player.seek(static_cast<std::size_t>(std::clamp(frame, 0LL, static_cast<long long>(audio->frames()))));
}

std::size_t App::timelineFrame(int x) const {
    const int offset = std::clamp(x, timelineStart, timelineEnd) - timelineStart;
    return static_cast<std::uint64_t>(audio->frames()) * offset / (timelineEnd - timelineStart);
}

std::optional<LoopRange> App::draggedLoop(int x) const {
    if (std::abs(x - dragStartX) < 4) return {};
    const auto start = timelineFrame(std::min(dragStartX, x));
    const auto end = timelineFrame(std::max(dragStartX, x));
    if (start == end) return {};
    return LoopRange {start, end};
}

void App::setLoop(std::optional<LoopRange> range) {
    clip = range;
    loopStart.reset();
    player.setLoop(range);
    dirty = true;
}

void App::click(int id) {
    status.clear();
    switch (id) {
    case Home: panel = Panel::Main; capturing = -1; break;
    case ChooseTrack: case Library:
        stopHearingPlayback();
        if (panel != Panel::Library || id == ChooseTrack) {
            page = (active ? session->trial.track : firstTrackIndex().value_or(0)) / pageSize;
        }
        panel = Panel::Library;
        capturing = -1;
        break;
    case RandomTrack:
        if (active && session->trackCount > 1) selectTrack(session->randomOtherTrack());
        break;
    case Preferences:
        stopHearingPlayback();
        panel = Panel::Preferences;
        capturing = -1;
        break;
    case OpenProject: openLink(L"https://github.com/xudon9/GoldenEar"); break;
    case OpenReleases: openLink(L"https://github.com/xudon9/GoldenEar/releases"); break;
    case OpenTrackCredits: openLink(L"https://github.com/xudon9/GoldenEar/blob/main/assets/tracks/LICENSE.md"); break;
    case ChooseFfmpeg: chooseFfmpeg(); break;
    case ResetFfmpeg: setFfmpeg({}); break;
    case Import: importTracks(); break;
    case LadderTrialCount: case HearingLadderTrialCount: case CacheLimitEdit:
        SetFocus(numberEditFor(id));
        break;
    case ToggleAdvancedSetup:
        if (advancedSetupOpen) collapseAdvancedSetup();
        else advancedSetupOpen = true;
        break;
    case TogglePractice: if (!active) { settings.practice = !settings.practice; save(); } break;
    case RestartOnFinishOption:
        settings.restartOnFinish = !settings.restartOnFinish;
        if (!settings.restartOnFinish) restartPending = false;
        save();
        break;
    case ShuffleTracksOption:
        settings.shuffleTracks = !settings.shuffleTracks;
        if (active) {
            session->shuffleTracks = settings.shuffleTracks;
            if (audio) prefetchNextAudio();
        }
        save();
        break;
    case ApplyCacheLimit:
        if (draftCacheLimitMiB && *draftCacheLimitMiB != settings.cacheLimitMiB) {
            settings.cacheLimitMiB = *draftCacheLimitMiB;
            encodedAudioCache.setByteLimit(settings.cacheLimitMiB * bytesPerMiB);
            if (active && (audio || settings.cacheLimitMiB == 0)) prefetchNextAudio();
            else prefetchFirstAudio();
            save();
        }
        break;
    case ClearEncodedAudioCache:
        if (nextEncoded) {
            nextEncoded->replaceWhenStopped = false;
            nextEncoded->worker.request_stop();
        }
        encodedAudioCache.clear();
        status = t(Text::EncodedAudioCacheCleared);
        break;
    case Start: start(); break;
    case Finish: finish(settings.restartOnFinish); break;
    case BackToSetup: finish(false); break;
    case HearingReference: playHearing(true); break;
    case HearingPlay: playHearing(); break;
    case HearingZero: case HearingOne: case HearingTwo: case HearingThree:
        if (hearingActive && trialPlayed && !playingToneFrames && hearing->submit(id - HearingZero)) {
            focused = hearing->complete() ? BackToSetup : HearingNext;
        }
        break;
    case HearingNext:
        if (hearingActive && hearing->advance()) {
            focused = HearingPlay;
            playHearing();
        }
        break;
    case Retry: prepare(); break;
    case OpenWaveforms: openWaveformWindow(); break;
    case AccentColorButton: chooseAccentColor(); break;
    case ResetAccentColor:
        if (settings.accentColor) {
            settings.accentColor.reset();
            updateAppearance();
            save();
        }
        break;
    case Next: case NextAndPlay: case Skip: {
        if (!active || session->complete() || preparation.joinable()) break;
        const bool next = id == Next || id == NextAndPlay;
        if (next != (session->trial.response >= 0)) break;
        advanceTrial(next ? Advance::Next : Advance::Skip, id == NextAndPlay);
        break;
    }
    case Seek: if (active && audio && panel == Panel::Main) player.seek(timelineFrame(pointer.x)); break;
    case MarkLoop: {
        if (!active || !audio) break;
        const auto state = player.state();
        if (!loopStart) {
            if (state.loop) setLoop({});
            loopStart = state.position;
        } else if (*loopStart != state.position) {
            setLoop(LoopRange {std::min(*loopStart, state.position), std::max(*loopStart, state.position)});
        }
        break;
    }
    case ClearLoop: if (active && audio) setLoop({}); break;
    case PlayPause: if (active && audio) player.toggle(); break;
    case Rewind: case FastForward:
        movePlayhead(static_cast<long long>(player.state().position) +
                     (id == Rewind ? -seekStepSeconds : seekStepSeconds) * player.sampleRate());
        break;
    case SelectA: case SelectB: case SelectX: choose(id - SelectA); break;
    case Toggle: choose(1 - lastAB); break;
    case SubmitA: case SubmitB:
        if (active && audio && session->submit(id - SubmitA)) focused = session->complete() ? BackToSetup : Next;
        break;
    case PreviousPage: if (page > 0) --page; break;
    case NextPage: if ((page + 1) * pageSize < trackCount()) ++page; break;
    case ToggleBundled:
        if (!active && !bundledTracks.empty()) {
            settings.includeBundled = !settings.includeBundled;
            if (!settings.includeBundled && std::any_of(bundledTracks.begin(), bundledTracks.end(),
                    [&](const auto& track) { return track.path == firstTrack; })) firstTrack.clear();
            page = 0;
            save();
            prefetchFirstAudio();
        }
        break;
    case ResetKeys: settings.keys = defaultKeys; capturing = -1; save(); break;
    default:
        if (id >= PreferenceBase && id < PreferenceBase + static_cast<int>(preferencePages.size())) {
            preferencePage = static_cast<PreferencePage>(id - PreferenceBase);
            capturing = -1;
        } else if (id >= ModeBase && id < ModeBase + static_cast<int>(modeNames.size()) && !active) {
            stopHearingPlayback();
            hearingError = AudioIssue::None;
            settings.mode = static_cast<Mode>(id - ModeBase);
            save();
            prefetchFirstAudio();
        } else if (id >= HearingFrequencyBase && id < HearingFrequencyBase + static_cast<int>(hearingFrequencies.size()) && !hearingActive) {
            const auto enabled = settings.hearingEnabled ^ (1U << (id - HearingFrequencyBase));
            if (enabled) { settings.hearingEnabled = enabled; save(); }
            else status = t(Text::HearingNoFrequency);
        } else if (id >= DifficultyBase && id < DifficultyBase + 2 && !active && !hearingActive) {
            auto& difficulty = settings.mode == Mode::HearingRange ? settings.hearingDifficulty : settings.difficulty;
            difficulty = static_cast<Difficulty>(id - DifficultyBase);
            save();
            prefetchFirstAudio();
        } else if (id >= ProfileBase && id < ProfileBase + static_cast<int>(profiles.size()) && !active &&
                   profiles[id - ProfileBase].codec == settings.codec) {
            const auto enabled = settings.enabled ^ (1U << (id - ProfileBase));
            if (enabled & profileMask(settings.codec)) {
                settings.enabled = enabled;
                save();
                prefetchFirstAudio();
            } else status = t(Text::NoProfile);
        } else if (id >= KeyBase && id < KeyBase + static_cast<int>(KeyCount)) {
            capturing = id - KeyBase;
        } else if (id >= ThemeBase && id <= ThemeBase + static_cast<int>(ThemeSetting::Dark)) {
            settings.theme = static_cast<ThemeSetting>(id - ThemeBase);
            updateAppearance();
            save();
        } else if (id >= LanguageBase && id <= LanguageBase + static_cast<int>(LanguageSetting::Spanish)) {
            settings.language = static_cast<LanguageSetting>(id - LanguageBase);
            updateLanguage();
            save();
        } else if (id >= PickTrackBase && id < PickTrackBase + static_cast<int>(pageSize) &&
                   panel == Panel::Library) {
            selectTrack(page * pageSize + (id - PickTrackBase));
        } else if (id >= RemoveBase && id < RemoveBase + static_cast<int>(pageSize) && !active) {
            const auto index = page * pageSize + (id - RemoveBase);
            const auto bundledCount = bundledTrackCount();
            if (index >= bundledCount && index < trackCount()) {
                if (trackPath(index) == firstTrack) firstTrack.clear();
                settings.tracks.erase(settings.tracks.begin() + static_cast<std::ptrdiff_t>(index - bundledCount));
                if (page > 0 && page * pageSize >= trackCount()) --page;
                status = t(Text::TrackRemoved);
                save();
                prefetchFirstAudio();
            }
        }
        break;
    }
    dirty = true;
}

void App::navigate(bool backwards) {
    if (hits.empty()) return;
    const auto found = std::find_if(hits.begin(), hits.end(), [&](const Hit& hit) { return hit.id == focused; });
    const auto count = hits.size();
    const auto step = backwards ? count - 1 : 1;
    auto index = found == hits.end() ? (backwards ? 0 : count - 1) : static_cast<std::size_t>(found - hits.begin());
    for (std::size_t i = 0; i < count; ++i) {
        index = (index + step) % count;
        const auto& next = hits[index];
        if (next.role == ControlRole::Radio && !next.checked) continue;
        focused = next.id;
        const auto edit = numberEditFor(focused);
        if (focused == CodecPicker) {
            SetFocus(codecPicker);
        } else if (edit) {
            SetFocus(edit);
            SendMessageW(edit, EM_SETSEL, 0, -1);
        } else if (const auto child = GetFocus(); child == codecPicker || isNumberEdit(child)) {
            SetFocus(window);
        }
        dirty = true;
        return;
    }
}

void App::key(int code, bool repeat) {
    if (capturing >= 0) {
        if (repeat) return;
        if (code == VK_ESCAPE) {
            capturing = -1;
            status.clear();
        } else if (!bindable(code) || ((GetKeyState(VK_CONTROL) | GetKeyState(VK_SHIFT)) & 0x8000)) {
            status = t(Text::ReservedKeys);
        } else {
            const auto other = std::find(settings.keys.begin(), settings.keys.end(), code);
            if (other != settings.keys.end() && other - settings.keys.begin() != capturing) {
                status = locale.format(Text::DuplicateKey, t(shortcutNames[other - settings.keys.begin()]));
            } else {
                settings.keys[capturing] = code;
                capturing = -1;
                status.clear();
                save();
            }
        }
        dirty = true;
        return;
    }
    if (code == VK_TAB) {
        if (!repeat) navigate((GetKeyState(VK_SHIFT) & 0x8000) != 0);
        return;
    }
    if (code == VK_ESCAPE && panel != Panel::Main) { click(Home); focused = Home; return; }
    if (panel == Panel::Preferences && focused >= PreferenceBase &&
        focused < PreferenceBase + static_cast<int>(preferencePages.size()) && (code == VK_LEFT || code == VK_RIGHT)) {
        const int count = static_cast<int>(preferencePages.size());
        const int step = code == VK_RIGHT ? 1 : count - 1;
        focused = PreferenceBase + (focused - PreferenceBase + step) % count;
        click(focused);
        return;
    }
    const auto current = std::find_if(hits.begin(), hits.end(), [&](const Hit& hit) { return hit.id == focused; });
    if (code == VK_RETURN) {
        if (!repeat && focused != Seek && current != hits.end()) click(focused);
        return;
    }
    if (code == VK_SPACE && current != hits.end() && (current->role != ControlRole::Action || focused == ToggleAdvancedSetup)) {
        if (!repeat) click(focused);
        return;
    }
    const bool arrowBack = code == VK_LEFT || code == VK_UP;
    if (current != hits.end() && current->role == ControlRole::Radio && (arrowBack || code == VK_RIGHT || code == VK_DOWN)) {
        const auto inGroup = [group = current->group](const Hit& hit) { return hit.group == group; };
        const auto first = std::find_if(hits.begin(), current, inGroup);
        const auto last = std::find_if_not(current, hits.end(), inGroup);
        const auto count = last - first;
        const auto step = arrowBack ? count - 1 : 1;
        focused = (first + (current - first + step) % count)->id;
        click(focused);
        return;
    }
    if (panel != Panel::Main || ((GetKeyState(VK_CONTROL) | GetKeyState(VK_SHIFT)) & 0x8000)) return;
    if (hearingActive) {
        if (repeat) return;
        const auto answer = std::find(hearingAnswerKeys.begin(), hearingAnswerKeys.end(), code);
        if (answer != hearingAnswerKeys.end()) click(HearingZero + static_cast<int>(answer - hearingAnswerKeys.begin()));
        else if (code == VK_SPACE || code == settings.keys[Play]) click(hearing->current().response ? HearingNext : HearingPlay);
        return;
    }
    if (!active) return;
    constexpr std::array controls {SelectA, SelectB, SelectX, Toggle, PlayPause, Rewind, FastForward, SubmitA, SubmitB};
    for (std::size_t i = 0; i < settings.keys.size(); ++i) {
        if (settings.keys[i] == code && (!repeat || i == Back || i == Forward)) {
            click(i == Play && session->trial.response >= 0 && !session->complete() ? NextAndPlay : controls[i]);
        }
    }
}

void App::paint() {
    const auto setVisible = [&](HWND child, bool show) {
        if (!child || show == ((GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0)) return;
        if (!show && GetFocus() == child) SetFocus(window);
        ShowWindow(child, show ? SW_SHOWNA : SW_HIDE);
    };
    const auto setInputVisible = [&](const NumberInput& input, bool show) {
        setVisible(input.edit, show);
        setVisible(input.spinner, show);
    };
    const bool setupVisible = panel == Panel::Main && !active && !hearingActive;
    const bool advancedVisible = setupVisible && advancedSetupOpen;
    const bool hearingMode = settings.mode == Mode::HearingRange;
    setVisible(codecPicker, setupVisible && !hearingMode);
    setInputVisible(ladderCount, advancedVisible && !hearingMode && settings.difficulty == Difficulty::Ladder);
    setInputVisible(hearingLadderCount, advancedVisible && hearingMode && settings.hearingDifficulty == Difficulty::Ladder);
    setInputVisible(cacheLimit, panel == Panel::Preferences && preferencePage == PreferencePage::Session);
    PAINTSTRUCT paintInfo {};
    HDC target = BeginPaint(window, &paintInfo);
    RECT client {};
    GetClientRect(window, &client);
    HDC memory = CreateCompatibleDC(target);
    void* pixels = nullptr;
    HBITMAP bitmap = nullptr;
    if (acrylicBackdrop && client.right > 0 && client.bottom > 0) {
        BITMAPINFO info {};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = client.right;
        info.bmiHeader.biHeight = -client.bottom;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        bitmap = CreateDIBSection(target, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    }
    if (!bitmap) bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
    if (memory && bitmap) {
        SelectObject(memory, bitmap);
        SelectObject(memory, GetStockObject(DC_BRUSH));
        SelectObject(memory, GetStockObject(DC_PEN));
        const auto background = colors.background;
        // Mark the background in the alpha byte so an opaque GDI fill can use the same RGB color.
        const auto backdropBase = 0x01000000U | dibRgb(GetRValue(background), GetGValue(background), GetBValue(background));
        std::span<std::uint32_t> backdropPixels;
        if (pixels) {
            backdropPixels = {static_cast<std::uint32_t*>(pixels), static_cast<std::size_t>(client.right) * client.bottom};
            std::fill(backdropPixels.begin(), backdropPixels.end(), backdropBase);
        } else {
            SetDCBrushColor(memory, background);
            FillRect(memory, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        const auto layout = Layout::forWindow(window);
        SaveDC(memory);
        SetMapMode(memory, MM_ANISOTROPIC);
        SetWindowExtEx(memory, width, height, nullptr);
        SetViewportExtEx(memory, layout.w, layout.h, nullptr);
        SetViewportOrgEx(memory, layout.x, layout.y, nullptr);
        const bool deviceText = updatePaintFonts(layout.h);
        Canvas canvas(memory, deviceText ? paintFonts : fonts, colors, deviceText ? layout.w : 0);
        draw(canvas);
        RestoreDC(memory, -1);
        if (pixels) {
            GdiFlush();
            tintBackdropPixels(backdropPixels, backdropBase, background, backdropOpacity);
        }
        BitBlt(target, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
    }
    if (memory) DeleteDC(memory);
    if (bitmap) DeleteObject(bitmap);
    EndPaint(window, &paintInfo);
    dirty = false;
}

LRESULT CALLBACK App::procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    return app ? app->message(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
}

LRESULT App::message(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        layoutNativeControls();
        dirty = true;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_SETTINGCHANGE: updateLanguage(); updateAppearance(); dirty = true; return 0;
    case WM_THEMECHANGED: case WM_SYSCOLORCHANGE: case WM_DWMCOMPOSITIONCHANGED: updateAppearance(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(); return 0;
    case WM_TIMER: poll(); return 0;
    case WM_KEYDOWN: key(static_cast<int>(wParam), (lParam & (1LL << 30)) != 0); return 0;
    case WM_COMMAND: {
        const auto child = reinterpret_cast<HWND>(lParam);
        const int id = LOWORD(wParam);
        if (child && child == codecPicker) {
            const auto event = HIWORD(wParam);
            if (event == CBN_SETFOCUS) focused = CodecPicker;
            if (event == CBN_SELENDCANCEL) restoreCodecSelection();
            if (event == CBN_SELENDOK || (event == CBN_SELCHANGE && !ComboBox_GetDroppedState(codecPicker))) {
                commitCodecSelection();
            }
            dirty = true;
            return 0;
        }
        if (!child || child != numberEditFor(id)) break;
        if (HIWORD(wParam) == EN_CHANGE) {
            if (id == LadderTrialCount) readLadderCount(child, settings.trialsPerLevel, validLadderCount);
            else if (id == HearingLadderTrialCount) readLadderCount(child, settings.hearingTrialsPerFrequency, validHearingLadderCount);
            else readCacheLimit();
        }
        if (HIWORD(wParam) == EN_SETFOCUS) focused = id;
        dirty = true;
        return 0;
    }
    case WM_MEASUREITEM: {
        const auto item = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (!item || item->CtlID != CodecPicker) break;
        item->itemHeight = 24;
        return TRUE;
    }
    case WM_DRAWITEM: {
        const auto item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!item || item->hwndItem != codecPicker) break;
        const auto dc = item->hDC;
        const bool selected = (item->itemState & ODS_SELECTED) != 0;
        SetDCBrushColor(dc, selected ? colors.selected : colors.raised);
        FillRect(dc, &item->rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (item->itemID < codecs.size()) {
            auto area = item->rcItem;
            InflateRect(&area, -6, 0);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, selected ? colors.selectedText : colors.textColor);
            const auto name = codecName(codecs[item->itemID]);
            DrawTextW(dc, name.data(), static_cast<int>(name.size()), &area, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        if ((item->itemState & (ODS_FOCUS | ODS_NOFOCUSRECT)) == ODS_FOCUS) DrawFocusRect(dc, &item->rcItem);
        return TRUE;
    }
    case WM_NOTIFY: {
        const auto header = reinterpret_cast<const NMHDR*>(lParam);
        if (!header || header->code != UDN_DELTAPOS) break;
        const int delta = reinterpret_cast<const NMUPDOWN*>(lParam)->iDelta;
        if (header->hwndFrom == ladderCount.spinner) {
            stepNumber(ladderCount.edit, settings.trialsPerLevel, 1, Session::maxTrialsPerLevel, delta);
        } else if (header->hwndFrom == hearingLadderCount.spinner) {
            stepNumber(hearingLadderCount.edit, settings.hearingTrialsPerFrequency, 1, HearingSession::maxTrialsPerFrequency, delta);
        } else if (header->hwndFrom == cacheLimit.spinner) {
            stepNumber(cacheLimit.edit, draftCacheLimitMiB.value_or(settings.cacheLimitMiB), 0, maxCacheLimitMiB, delta);
        } else {
            break;
        }
        return TRUE;
    }
    case WM_CTLCOLOREDIT:
        if (isNumberEdit(reinterpret_cast<HWND>(lParam))) {
            const auto dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, colors.textColor);
            SetBkColor(dc, colors.raised);
            SetDCBrushColor(dc, colors.raised);
            return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
        }
        break;
    case WM_CTLCOLORLISTBOX: {
        const auto dc = reinterpret_cast<HDC>(wParam);
        SetDCBrushColor(dc, colors.raised);
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    }
    case WM_GETMINMAXINFO: {
        auto& info = *reinterpret_cast<MINMAXINFO*>(lParam);
        info.ptMinTrackSize = {820, 530};
        return 0;
    }
    case WM_MOUSEMOVE:
        pointer = Layout::forWindow(window).point(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (pressed == Seek) dragCurrentX = pointer.x;
        if (!tracking) {
            TRACKMOUSEEVENT event {sizeof(event), TME_LEAVE, window, 0};
            tracking = TrackMouseEvent(&event) != 0;
        }
        dirty = true;
        return 0;
    case WM_MOUSELEAVE: pointer = {-1, -1}; tracking = false; dirty = true; return 0;
    case WM_LBUTTONDOWN:
        pointer = Layout::forWindow(window).point(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        for (const auto& hit : hits) {
            if (PtInRect(&hit.area, pointer)) {
                focused = pressed = hit.id;
                if (pressed == Seek) dragStartX = dragCurrentX = pointer.x;
                SetFocus(window);
                SetCapture(window);
                dirty = true;
                break;
            }
        }
        return 0;
    case WM_LBUTTONUP: {
        pointer = Layout::forWindow(window).point(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        const int pressedId = pressed;
        pressed = 0;
        if (GetCapture() == window) ReleaseCapture();
        if (pressedId == Seek && active && audio && panel == Panel::Main) {
            if (const auto range = draggedLoop(pointer.x)) {
                setLoop(range);
                return 0;
            }
        }
        const bool inside = std::any_of(hits.begin(), hits.end(), [&](const Hit& hit) {
            return hit.id == pressedId && PtInRect(&hit.area, pointer);
        });
        if (inside) click(pressedId);
        return 0;
    }
    case WM_CAPTURECHANGED: pressed = 0; dirty = true; return 0;
    case WM_DESTROY: KillTimer(window, 1); PostQuitMessage(0); return 0;
    default: break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int App::run(HINSTANCE instance, int show) {
    const CommonControlsTheme controlsTheme(instance);
    WNDCLASSEXW windowClass {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = procedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_GOLDEN_EAR));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_GOLDEN_EAR), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    headerIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_GOLDEN_EAR), IMAGE_ICON, 64, 64, 0));
    windowClass.lpszClassName = L"GoldenEarWindow";
    if (!RegisterClassExW(&windowClass)) return 1;
    constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    const auto outer = startupWindowBounds(style);
    HWND created = CreateWindowExW(0, windowClass.lpszClassName, L"Golden Ear", style,
        outer.left, outer.top, outer.right - outer.left, outer.bottom - outer.top, nullptr, nullptr, instance, this);
    if (!created) return 1;
    codecPicker = CreateWindowExW(0, L"COMBOBOX", nullptr,
        WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | CBS_NOINTEGRALHEIGHT,
        0, 0, 0, 0, created, reinterpret_cast<HMENU>(static_cast<INT_PTR>(CodecPicker)), instance, nullptr);
    if (!codecPicker) {
        DestroyWindow(created);
        return 1;
    }
    for (const auto codec : codecs) {
        const int index = ComboBox_AddString(codecPicker, codecName(codec).data());
        if (index < 0) {
            DestroyWindow(created);
            return 1;
        }
        if (codec == settings.codec) ComboBox_SetCurSel(codecPicker, index);
    }
    const INITCOMMONCONTROLSEX commonControls {sizeof(INITCOMMONCONTROLSEX), ICC_UPDOWN_CLASS};
    const bool spinnersAvailable = InitCommonControlsEx(&commonControls) != FALSE;
    const auto numberInput = [&](int id, std::size_t value) {
        NumberInput input;
        input.edit = CreateWindowExW(0, L"EDIT", std::to_wstring(value).c_str(),
            WS_CHILD | WS_TABSTOP | ES_CENTER | ES_NUMBER | ES_AUTOHSCROLL, 0, 0, 0, 0, created,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        if (!spinnersAvailable || !input.edit) return input;
        input.spinner = CreateWindowExW(0, UPDOWN_CLASSW, nullptr, WS_CHILD | UDS_ARROWKEYS | UDS_HOTTRACK,
            0, 0, 0, 0, created, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id + 1000)), instance, nullptr);
        if (input.spinner) {
            SendMessageW(input.spinner, UDM_SETBUDDY, reinterpret_cast<WPARAM>(input.edit), 0);
            // Use relative spin events to keep the edit's validation and support the full cache limit range.
            SendMessageW(input.spinner, UDM_SETRANGE32, static_cast<WPARAM>(-1), 1);
            SendMessageW(input.spinner, UDM_SETPOS32, 0, 0);
        }
        return input;
    };
    ladderCount = numberInput(LadderTrialCount, settings.trialsPerLevel);
    hearingLadderCount = numberInput(HearingLadderTrialCount, settings.hearingTrialsPerFrequency);
    cacheLimit = numberInput(CacheLimitEdit, settings.cacheLimitMiB);
    if (!ladderCount.edit || !hearingLadderCount.edit || !cacheLimit.edit) {
        DestroyWindow(created);
        return 1;
    }
    const bool bufferedPaintReady = SUCCEEDED(BufferedPaintInit());
    if (bufferedPaintReady) {
        const auto acrylic = reinterpret_cast<DWORD_PTR>(&acrylicBackdrop);
        SetWindowSubclass(codecPicker, paintNativeControl, 0, acrylic);
        for (const auto& input : {ladderCount, hearingLadderCount, cacheLimit}) {
            SetWindowSubclass(input.edit, paintNativeControl, 0, acrylic);
            if (input.spinner) SetWindowSubclass(input.spinner, paintNativeControl, 0, acrylic);
        }
    }
    layoutNativeControls();
    updateAppearance();
    SetTimer(created, 1, 33, nullptr);
    ShowWindow(created, show);
    UpdateWindow(created);
    prefetchFirstAudio();
    MSG msg {};
    int result = 0;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (msg.message == WM_KEYDOWN && (msg.hwnd == codecPicker || ComboBox_GetDroppedState(codecPicker))) {
            const bool repeat = (msg.lParam & (1LL << 30)) != 0;
            if (msg.wParam == VK_TAB || msg.wParam == VK_ESCAPE) {
                if (ComboBox_GetDroppedState(codecPicker)) {
                    restoreCodecSelection();
                    ComboBox_ShowDropdown(codecPicker, FALSE);
                }
                if (msg.wParam == VK_TAB) key(VK_TAB, repeat);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                if (!repeat) {
                    const bool open = ComboBox_GetDroppedState(codecPicker) != FALSE;
                    if (open) commitCodecSelection();
                    ComboBox_ShowDropdown(codecPicker, !open);
                }
                continue;
            }
        }
        if (msg.message == WM_KEYDOWN && isNumberEdit(msg.hwnd)) {
            const bool repeat = (msg.lParam & (1LL << 30)) != 0;
            if (msg.wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                SendMessageW(msg.hwnd, EM_SETSEL, 0, -1);
                continue;
            }
            if (msg.wParam == VK_TAB) {
                key(VK_TAB, repeat);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                if (!repeat) {
                    if (msg.hwnd != cacheLimit.edit && panel == Panel::Main) click(Start);
                    else if (msg.hwnd == cacheLimit.edit && panel == Panel::Preferences && preferencePage == PreferencePage::Session) {
                        click(ApplyCacheLimit);
                    }
                }
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (bufferedPaintReady) BufferedPaintUnInit();
    return result < 0 ? 1 : static_cast<int>(msg.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    // Disable IME for the process before creating any windows.
    ImmDisableIME(static_cast<DWORD>(-1));
    SetProcessDPIAware();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = 1;
    Language fallback = Language::English;
    try {
        fallback = resolveLanguage(LanguageSetting::Auto);
        App app;
        result = app.run(instance, show);
    } catch (const std::exception&) {
        MessageBoxW(nullptr, Localizer(fallback).get(Text::UnexpectedError).data(), L"Golden Ear", MB_OK | MB_ICONERROR);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return result;
}
