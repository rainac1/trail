#include "config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

namespace {

bool ParseMode(const wchar_t* s, TrailMode& out) {
  if (!s) return false;
  if (_wcsicmp(s, L"array") == 0) {
    out = TrailMode::Array;
    return true;
  }
  if (_wcsicmp(s, L"blur") == 0) {
    out = TrailMode::Blur;
    return true;
  }
  if (_wcsicmp(s, L"both") == 0) {
    out = TrailMode::Both;
    return true;
  }
  return false;
}

bool ParseBool(const wchar_t* s, bool& out) {
  if (!s) return false;
  if (_wcsicmp(s, L"1") == 0 || _wcsicmp(s, L"true") == 0 || _wcsicmp(s, L"yes") == 0 ||
      _wcsicmp(s, L"on") == 0) {
    out = true;
    return true;
  }
  if (_wcsicmp(s, L"0") == 0 || _wcsicmp(s, L"false") == 0 || _wcsicmp(s, L"no") == 0 ||
      _wcsicmp(s, L"off") == 0) {
    out = false;
    return true;
  }
  return false;
}

bool ParseDouble(const wchar_t* s, double& out) {
  if (!s || s[0] == L'\0') return false;
  wchar_t* end = nullptr;
  const double v = std::wcstod(s, &end);
  if (end == s || !std::isfinite(v)) return false;
  out = v;
  return true;
}

bool ParseInt(const wchar_t* s, int& out) {
  if (!s || s[0] == L'\0') return false;
  wchar_t* end = nullptr;
  const long v = std::wcstol(s, &end, 10);
  if (end == s) return false;
  out = static_cast<int>(v);
  return true;
}

void ClampConfig(AppConfig& cfg) {
  cfg.blurOpacity = std::clamp(cfg.blurOpacity, 0.0, 8.0);
  cfg.windowScale = std::clamp(cfg.windowScale, 0.1, 4.0);
  cfg.maxSprites = std::clamp(cfg.maxSprites, 1, 512);
  cfg.opacityBase = std::clamp(cfg.opacityBase, 1.0, 100.0);
}

bool BuildIniPath(wchar_t outPath[MAX_PATH]) {
  wchar_t exePath[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return false;
  wchar_t* sep = std::wcsrchr(exePath, L'\\');
  if (!sep) return false;
  *(sep + 1) = L'\0';
  return swprintf_s(outPath, MAX_PATH, L"%lstrail.ini", exePath) > 0;
}

void LoadFromIni(const wchar_t* path, AppConfig& cfg) {
  const DWORD attr = GetFileAttributesW(path);
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return;

  cfg.loadedIni = true;
  wcsncpy_s(cfg.iniPath, path, _TRUNCATE);

  wchar_t buf[128]{};
  if (GetPrivateProfileStringW(L"Trail", L"mode", L"", buf, 128, path) > 0) {
    ParseMode(buf, cfg.mode);
  }
  if (GetPrivateProfileStringW(L"Trail", L"hide_cursor", L"", buf, 128, path) > 0) {
    if (_wcsicmp(buf, L"auto") == 0) {
      cfg.hideCursorOverride = -1;
    } else {
      bool b = false;
      if (ParseBool(buf, b)) cfg.hideCursorOverride = b ? 1 : 0;
    }
  }
  if (GetPrivateProfileStringW(L"Trail", L"blur_opacity", L"", buf, 128, path) > 0) {
    ParseDouble(buf, cfg.blurOpacity);
  }
  if (GetPrivateProfileStringW(L"Trail", L"window_scale", L"", buf, 128, path) > 0) {
    ParseDouble(buf, cfg.windowScale);
  }
  if (GetPrivateProfileStringW(L"Trail", L"sprites", L"", buf, 128, path) > 0) {
    ParseInt(buf, cfg.maxSprites);
  }
  if (GetPrivateProfileStringW(L"Trail", L"opacity_base", L"", buf, 128, path) > 0) {
    ParseDouble(buf, cfg.opacityBase);
  }
  if (GetPrivateProfileStringW(L"Trail", L"log", L"", buf, 128, path) > 0) {
    ParseBool(buf, cfg.enableLog);
  }
}

}  // namespace

void LoadAppConfig(int argc, wchar_t** argv, AppConfig& out) {
  out = AppConfig{};

  // 1) 优先处理无需加载配置或单实例的特殊模式。
  for (int i = 1; i < argc; ++i) {
    if (std::wcscmp(argv[i], L"--watch-parent") == 0 && i + 1 < argc) {
      out.watchParent = true;
      out.parentPid = static_cast<DWORD>(std::wcstoul(argv[i + 1], nullptr, 10));
      if (i + 2 < argc) wcsncpy_s(out.watchEvent, argv[i + 2], _TRUNCATE);
      return;
    }
    if (std::wcscmp(argv[i], L"--restore-cursors") == 0) {
      out.restoreCursors = true;
      return;
    }
    if (std::wcscmp(argv[i], L"--help") == 0) {
      out.showHelp = true;
      return;
    }
  }

  // 2) 从 exe 同目录可选的 trail.ini 加载默认值。
  wchar_t iniPath[MAX_PATH]{};
  if (BuildIniPath(iniPath)) {
    LoadFromIni(iniPath, out);
  }

  // 3) 命令行参数覆盖 INI 配置。
  for (int i = 1; i < argc; ++i) {
    const wchar_t* a = argv[i];
    const wchar_t* value = (i + 1 < argc) ? argv[i + 1] : nullptr;
    if (std::wcscmp(a, L"--mode") == 0 && value) {
      ParseMode(value, out.mode);
      ++i;
    } else if (std::wcscmp(a, L"--hide-cursor") == 0) {
      out.hideCursorOverride = 1;
    } else if (std::wcscmp(a, L"--no-hide-cursor") == 0) {
      out.hideCursorOverride = 0;
    } else if (std::wcscmp(a, L"--blur-opacity") == 0 && value) {
      ParseDouble(value, out.blurOpacity);
      ++i;
    } else if (std::wcscmp(a, L"--window-scale") == 0 && value) {
      ParseDouble(value, out.windowScale);
      ++i;
    } else if (std::wcscmp(a, L"--sprites") == 0 && value) {
      ParseInt(value, out.maxSprites);
      ++i;
    } else if (std::wcscmp(a, L"--opacity-base") == 0 && value) {
      ParseDouble(value, out.opacityBase);
      ++i;
    } else if (std::wcscmp(a, L"--log") == 0) {
      out.enableLog = true;
    }
  }

  ClampConfig(out);
}

void PrintUsage() {
  if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN &&
      AttachConsole(ATTACH_PARENT_PROCESS)) {
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
  }
  wprintf(
      L"Trail\n"
      L"Usage: trail.exe [options]\n"
      L"  --mode <array|blur|both>  rendering mode (default: blur)\n"
      L"  --hide-cursor             hide system cursors (default on in blur/both)\n"
      L"  --no-hide-cursor          keep system cursors visible (default in array)\n"
      L"  --blur-opacity <val>      motion blur opacity multiplier, 0..8 (default: 1.0)\n"
      L"  --window-scale <val>      shutter window scale vs frame period, 0.1..4 (default: 1.0)\n"
      L"  --sprites <n>             max discrete trail sprites, 1..512 (default: 64)\n"
      L"  --opacity-base <val>      ctz geometric opacity base, 1..100 (default: 1.618, 1=off)\n"
      L"  --log                     write diagnostic log to trail.log next to trail.exe\n"
      L"  --restore-cursors         restore default system cursors and exit\n"
      L"  --help                    show this help\n"
      L"\n"
      L"Optional config file: trail.ini next to trail.exe ([Trail] section, CLI overrides INI).\n"
      L"Quit: Ctrl+Alt+Q\n");
}
