/*colert
id = "android-screen"
name = "Трансляция экрана на PC (Android)"
version = "1.2.0"
kind = "utility"
summary = "Показывает экран телефона на компьютере и позволяет управлять им мышью и клавиатурой"
author = "dizion"
license = "GPL-3.0-or-later"
homepage = "https://github.com/ByDIZION/colert-utilities/blob/main/utilities/android-screen/main.cpp"
tags = ["телефон", "андроид", "трансляция", "экран", "зеркало", "scrcpy", "android", "phone", "mirror", "qr", "wi-fi"]
libs = ["winhttp", "bcrypt", "dwmapi", "gdi32", "comctl32", "uxtheme"]
description = """
Экран телефона открывается в отдельном окне, звук идёт на компьютер. Телефоном можно управлять мышью и клавиатурой, буфер обмена общий. Чтобы передать файл или установить APK, перетащите его в окно телефона.

Подключить телефон можно двумя способами:
• По QR-коду, без кабеля. Нужен Android 11 или новее. Экран откроется сразу после сканирования.
• Кабелем. Подойдёт Android 5 или новее, для звука нужен Android 11.

Утилита запоминает телефон: в следующий раз он подключится сам, без кода и кабеля. Приложения на телефоне и root не нужны.

QR-код сканируйте не обычной камерой, а из раздела «Отладка по Wi-Fi» на телефоне. Камера примет его за чужую сеть Wi-Fi и отключит телефон от вашей.

Для QR-кода и кабеля один раз включите на телефоне отладку:
1. «Настройки», «О телефоне», семь раз нажмите на номер сборки. Появится раздел «Для разработчиков».
2. Включите в нём «Отладку по Wi-Fi» для QR-кода или «Отладку по USB» для кабеля.
На Xiaomi, Redmi и POCO для управления мышью включите ещё «Отладку по USB (Настройки безопасности)».

При первом запуске скачивается движок [scrcpy](https://github.com/Genymobile/scrcpy) 5.2 (11 МБ, автор Romain Vimont, лицензия Apache 2.0).
"""
changes = """
1.2.0 (29.12.2026)
- После сканирования QR-кода экран открывается сам.
- Телефон после QR-кода подключается быстрее.
- На странице с кодом написано, чем его сканировать: обычная камера отключала телефон от Wi-Fi.
- Убраны «Без отладки» и галочка «Открывать экран сразу».

1.1.1 (29.12.2026)
- Ссылка на движок в описании.

1.1.0 (29.12.2026)
- Подключение по QR-коду.
- Утилита запоминает телефоны.
- Новое название.

1.0.0 (29.12.2026)
- Первая версия.
"""
*/

#include <bcrypt.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kEngine[] = L"scrcpy-win64-v5.2";
constexpr wchar_t kEngineHost[] = L"github.com";
constexpr wchar_t kEnginePath[] = L"/Genymobile/scrcpy/releases/download/v5.2/scrcpy-win64-v5.2.zip";
constexpr char kEngineHash[] = "f5f70ed1f7fa09577f1b6d79743623bfd52f325c5e4d3c37eec6771d8234e0fa";
constexpr size_t kEngineMax = 40u << 20;

// ---------------------------------------------------------------- Общее

struct Phone {
    std::string serial;
    std::wstring name;
    std::string hw;     // заводской номер: один и тот же по кабелю и по Wi-Fi
    std::string state;  // device, unauthorized, offline, saved
    bool wifi = false;
    bool operator==(const Phone&) const = default;
};

struct Options {
    int quality = 1;
    bool sound = true;
    bool dark = false;
    bool top = false;
};

using Matrix = std::vector<std::vector<bool>>;  // true: чёрный модуль QR-кода

HWND g_window;
// Намеренно не удаляется: ExitProcess вызывается из этого же потока, а деструктор живого потока роняет процесс.
std::thread& g_uiThread = *new std::thread;
HANDLE g_job;

// Общее состояние рабочего потока и окна.
std::mutex g_lock;
std::vector<Phone> g_phones;
std::wstring g_status = L"Запускаюсь";
bool g_statusBad = false;
bool g_ready = false;
Matrix g_qr;
HANDLE g_qrProcess = nullptr;
bool g_qrWanted = false;
std::vector<std::string> g_arrived;  // экран этих телефонов пора открыть
ULONGLONG g_openUntil = 0;           // после сканирования QR-кода ждём телефон до этого времени
std::string g_openHw;                // какой именно, если adb это сообщил
std::map<std::string, HANDLE> g_sessions;  // открытые окна телефонов

// Очередь команд рабочего потока.
std::condition_variable g_wake;
std::deque<std::function<void()>> g_tasks;
bool g_quit = false;

constexpr UINT WM_REFRESH = WM_APP + 1, WM_ARRIVED = WM_APP + 2, WM_PAIRED = WM_APP + 3, WM_SHOW = WM_APP + 4;

std::wstring Wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

void Refresh() {
    if (HWND w = g_window) PostMessageW(w, WM_REFRESH, 0, 0);
}

void Say(const std::wstring& text, bool bad = false) {
    {
        std::lock_guard lock(g_lock);
        if (g_status == text && g_statusBad == bad) return;
        g_status = text;
        g_statusBad = bad;
    }
    ColertLog(L"%ls", text.c_str());
    Refresh();
}

bool Quitting() {
    std::lock_guard lock(g_lock);
    return g_quit;
}

void Post(std::function<void()> task) {
    {
        std::lock_guard lock(g_lock);
        g_tasks.push_back(std::move(task));
    }
    g_wake.notify_all();
}

// ---------------------------------------------------------------- Память

std::wstring MemoryFile() { return ColertDataDir() + L"\\memory.ini"; }

std::wstring Recall(const wchar_t* section, const wchar_t* key, const wchar_t* fallback = L"") {
    wchar_t text[256];
    GetPrivateProfileStringW(section, key, fallback, text, 256, MemoryFile().c_str());
    return text;
}

void Remember(const wchar_t* section, const wchar_t* key, const wchar_t* value) {
    const std::wstring file = MemoryFile();
    // Без метки UTF-16 Windows запишет русские названия телефонов вопросительными знаками.
    HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(f, "\xFF\xFE", 2, &written, nullptr);
        CloseHandle(f);
    }
    if (value && Recall(section, key, L"\x1") == value) return;
    WritePrivateProfileStringW(section, key, value, file.c_str());
}

struct Saved {
    std::string hw;
    std::wstring name, address;
};

// Раздел [phones]: номер = адрес|название.
std::vector<Saved> SavedPhones() {
    std::vector<wchar_t> keys(8192);
    GetPrivateProfileStringW(L"phones", nullptr, L"", keys.data(), static_cast<DWORD>(keys.size()), MemoryFile().c_str());
    std::vector<Saved> all;
    for (const wchar_t* key = keys.data(); *key; key += wcslen(key) + 1) {
        const std::wstring value = Recall(L"phones", key);
        const size_t bar = value.find(L'|');
        if (bar == std::wstring::npos) continue;
        std::string hw;
        for (const wchar_t* c = key; *c; c++) hw += static_cast<char>(*c);
        all.push_back({ hw, value.substr(bar + 1), value.substr(0, bar) });
    }
    return all;
}

// ---------------------------------------------------------------- Запуск программ

std::wstring EngineDir() { return ColertDataDir() + L"\\" + kEngine; }
std::wstring Adb() { return EngineDir() + L"\\adb.exe"; }

// Правила кавычек CommandLineToArgvW.
std::wstring Quote(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

struct Child {
    HANDLE process = nullptr;
    HANDLE output = nullptr;
};

bool Start(const std::wstring& exe, const std::vector<std::wstring>& args, Child& child) {
    SECURITY_ATTRIBUTES inherit{ sizeof inherit, nullptr, TRUE };
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 0)) return false;
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    // Передаём только эти два дескриптора: иначе сервер adb унаследует чужие каналы и они не закроются.
    HANDLE handles[] = { write, nul };
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> memory(size);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = write;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles, nullptr, nullptr);

    std::wstring line = Quote(exe);
    for (const auto& a : args) line += L" " + Quote(a);
    const std::wstring dir = EngineDir();
    PROCESS_INFORMATION pi{};
    // Задание гарантирует, что adb и окна телефонов закроются вместе с утилитой, даже если она упадёт.
    const BOOL ok = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, dir.c_str(),
                                   &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    CloseHandle(write);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(read);
        return false;
    }
    AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    child = { pi.hProcess, read };
    return true;
}

// Запускает программу и ждёт. Возвращает код выхода, -1 если не запустилась или зависла.
int Run(const std::wstring& exe, const std::vector<std::wstring>& args, std::string& output, DWORD timeout) {
    output.clear();
    Child child;
    if (!Start(exe, args, child)) return -1;
    const ULONGLONG end = GetTickCount64() + timeout;
    DWORD code = static_cast<DWORD>(-1);
    for (;;) {
        // Канал может держать открытым сервер adb, поэтому читаем без ожидания и смотрим на сам процесс.
        const bool ended = WaitForSingleObject(child.process, 30) == WAIT_OBJECT_0;
        DWORD ready = 0;
        while (PeekNamedPipe(child.output, nullptr, 0, nullptr, &ready, nullptr) && ready) {
            char buffer[4096];
            DWORD got = 0;
            if (!ReadFile(child.output, buffer, std::min<DWORD>(ready, sizeof buffer), &got, nullptr) || !got) break;
            if (output.size() < (1u << 20)) output.append(buffer, got);
        }
        if (ended) {
            GetExitCodeProcess(child.process, &code);
            break;
        }
        if (GetTickCount64() > end || Quitting()) {
            TerminateProcess(child.process, 1);
            break;
        }
    }
    CloseHandle(child.output);
    CloseHandle(child.process);
    return static_cast<int>(code);
}

// ---------------------------------------------------------------- Движок

std::string Sha256(const std::vector<char>& data) {
    unsigned char hash[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                   static_cast<ULONG>(data.size()), hash, sizeof hash) != 0)
        return {};
    std::string text;
    for (unsigned char b : hash) {
        text += "0123456789abcdef"[b >> 4];
        text += "0123456789abcdef"[b & 15];
    }
    return text;
}

struct Internet {
    HINTERNET h = nullptr;
    ~Internet() {
        if (h) WinHttpCloseHandle(h);
    }
};

bool Download(std::vector<char>& data) {
    Internet session{ WinHttpOpen(L"Colert", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0) };
    if (!session.h) return false;
    WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 30000);
    Internet server{ WinHttpConnect(session.h, kEngineHost, INTERNET_DEFAULT_HTTPS_PORT, 0) };
    if (!server.h) return false;
    Internet request{ WinHttpOpenRequest(server.h, L"GET", kEnginePath, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) };
    if (!request.h || !WinHttpSendRequest(request.h, nullptr, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.h, nullptr))
        return false;
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
    if (status != 200) return false;
    std::vector<char> buffer(64 << 10);
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(request.h, buffer.data(), static_cast<DWORD>(buffer.size()), &got)) return false;
        if (!got) return true;
        data.insert(data.end(), buffer.begin(), buffer.begin() + got);
        if (data.size() > kEngineMax || Quitting()) return false;
        wchar_t text[80];
        swprintf(text, 80, L"Скачиваю движок: %zu из 11 МБ", data.size() >> 20);
        Say(text);
    }
}

bool PrepareEngine() {
    if (GetFileAttributesW(Adb().c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    Say(L"Скачиваю движок (один раз)");
    std::vector<char> zip;
    if (!Download(zip)) {
        Say(L"Не удалось скачать движок. Проверьте интернет, попробую ещё раз через минуту", true);
        return false;
    }
    if (Sha256(zip) != kEngineHash) {
        Say(L"Движок загрузился с ошибкой, попробую ещё раз через минуту", true);
        return false;
    }
    Say(L"Распаковываю движок");
    const std::wstring temp = ColertDataDir() + L"\\unpack", archive = temp + L"\\engine.zip";
    CreateDirectoryW(temp.c_str(), nullptr);
    HANDLE file = CreateFileW(archive.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written = 0;
    const bool saved = file != INVALID_HANDLE_VALUE &&
                       WriteFile(file, zip.data(), static_cast<DWORD>(zip.size()), &written, nullptr) && written == zip.size();
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);

    wchar_t system[MAX_PATH];
    GetSystemDirectoryW(system, MAX_PATH);
    std::string output;
    // tar есть в Windows 10 и 11 и умеет ZIP. Рабочая папка движка ещё не создана, поэтому создаём её заранее.
    CreateDirectoryW(EngineDir().c_str(), nullptr);
    const int code = saved ? Run(std::wstring(system) + L"\\tar.exe", { L"-xf", archive, L"-C", temp }, output, 60000) : -1;
    DeleteFileW(archive.c_str());
    RemoveDirectoryW(EngineDir().c_str());
    const bool moved = code == 0 && MoveFileW((temp + L"\\" + kEngine).c_str(), EngineDir().c_str());
    if (!moved) {
        ColertLog(L"tar: %d, ошибка %lu, %ls", code, GetLastError(), Wide(output).c_str());
        Say(L"Не удалось распаковать движок. Возможно, мешает антивирус", true);
    }
    return moved;
}

// ---------------------------------------------------------------- Телефоны

std::vector<Phone> ParsePhones(const std::string& text) {
    std::vector<Phone> phones;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        if (line.empty() || line[0] == '*' || line.starts_with("List of")) continue;
        Phone p;
        for (const char* state : { "device", "unauthorized", "offline", "authorizing", "connecting" }) {
            // В серийном номере беспроводного телефона бывают пробелы, поэтому ищем само состояние.
            size_t s = line.find(std::string(" ") + state);
            const size_t after = s == std::string::npos ? 0 : s + 1 + strlen(state);
            if (s == std::string::npos || (after < line.size() && line[after] != ' ')) continue;
            p.state = state;
            p.serial = line.substr(0, line.find_last_not_of(' ', s) + 1);
            break;
        }
        if (p.serial.empty()) continue;
        if (size_t m = line.find(" model:"); m != std::string::npos) {
            std::string model = line.substr(m + 7, line.find(' ', m + 7) - m - 7);
            std::replace(model.begin(), model.end(), '_', ' ');
            p.name = Wide(model);
        } else {
            p.name = Wide(p.serial);
        }
        p.wifi = p.serial.find(':') != std::string::npos || p.serial.find("._adb-tls") != std::string::npos;
        phones.push_back(p);
    }
    return phones;
}

std::wstring StateText(const Phone& p, bool open) {
    if (p.state == "saved") return L"Не в сети. Подключится сам, когда появится";
    if (p.state == "unauthorized" || p.state == "authorizing") return L"Разрешите отладку на экране телефона";
    if (p.state != "device") return L"Нет связи, переподключите телефон";
    return std::wstring(p.wifi ? L"По Wi-Fi" : L"По кабелю") + (open ? L", экран открыт" : L"");
}

bool Forgotten(const std::string& hw) { return !Recall(L"forgotten", Wide(hw).c_str()).empty(); }

// Узнаёт заводской номер и название, которое владелец дал телефону. Работает только в рабочем потоке.
void Identify(Phone& p) {
    static std::map<std::string, std::pair<std::string, std::wstring>> known;
    auto it = known.find(p.serial);
    if (it == known.end()) {
        std::string output;
        Run(Adb(), { L"-s", Wide(p.serial), L"shell", L"getprop ro.serialno; settings get global device_name" }, output, 8000);
        output.erase(std::remove(output.begin(), output.end(), '\r'), output.end());
        const size_t end = output.find('\n');
        std::string hw = output.substr(0, end), name = end == std::string::npos ? "" : output.substr(end + 1);
        name = name.substr(0, name.find('\n'));
        const bool good = !hw.empty() && hw.size() < 64 &&
                          std::all_of(hw.begin(), hw.end(), [](unsigned char c) { return isalnum(c) || c == '-' || c == '_' || c == '.'; });
        if (!good) return;  // телефон ещё просыпается, спросим в следующий раз
        std::wstring title = name.empty() || name == "null" ? p.name : Wide(name);
        std::replace(title.begin(), title.end(), L'|', L' ');
        it = known.emplace(p.serial, std::pair(hw, title.substr(0, 60))).first;
    }
    p.hw = it->second.first;
    p.name = it->second.second;
}

void Poll() {
    static std::set<std::string> online;
    std::string output;
    if (Run(Adb(), { L"devices", L"-l" }, output, 15000) != 0) {
        if (!Quitting()) Say(L"adb не отвечает. Закройте другие программы для телефона и подождите", true);
        return;
    }
    std::vector<Phone> phones;
    std::set<std::string> now;
    for (Phone& p : ParsePhones(output)) {
        p.hw = p.serial;
        if (p.state == "device") Identify(p);
        if (p.wifi && (p.state != "device" || Forgotten(p.hw))) {
            // Мёртвое соединение мешает подключиться заново.
            if (p.state != "connecting") Run(Adb(), { L"disconnect", Wide(p.serial) }, output, 5000);
            continue;
        }
        const bool known = p.state == "device" && (!p.wifi || p.hw != p.serial);
        if (known) {
            const std::wstring key = Wide(p.hw), old = Recall(L"phones", key.c_str());
            const bool direct = p.wifi && p.serial.ends_with(":5555");
            const std::wstring address = direct ? Wide(p.serial) : old.substr(0, old.find(L'|'));
            Remember(L"phones", key.c_str(), (address + L"|" + p.name).c_str());
            if (!p.wifi && Forgotten(p.hw)) Remember(L"forgotten", key.c_str(), nullptr);
            now.insert(p.hw);
        }
        // Один телефон по кабелю и по Wi-Fi показываем один раз, кабель важнее.
        auto twin = std::find_if(phones.begin(), phones.end(), [&](const Phone& other) { return other.hw == p.hw; });
        if (twin == phones.end()) {
            phones.push_back(p);
        } else if (twin->wifi && !p.wifi) {
            *twin = p;
        }
    }
    for (const Saved& s : SavedPhones()) {
        if (std::none_of(phones.begin(), phones.end(), [&](const Phone& p) { return p.hw == s.hw; }))
            phones.push_back({ s.hw, s.name, s.hw, "saved", true });
    }
    std::vector<std::string> arrived;
    std::set_difference(now.begin(), now.end(), online.begin(), online.end(), std::back_inserter(arrived));
    const bool moved = now != online;
    online = now;
    bool changed = false;
    {
        std::lock_guard lock(g_lock);
        changed = phones != g_phones || !g_ready;
        g_phones = phones;
        g_ready = true;
    }
    if (moved || changed) Say(now.empty() ? L"Жду телефон" : L"Готово");
    if (changed) Refresh();
    // Код только что отсканировали: показываем экран сами, как только телефон на связи.
    bool show = false;
    {
        std::lock_guard lock(g_lock);
        if (GetTickCount64() < g_openUntil) {
            if (!g_openHw.empty() && now.contains(g_openHw)) {
                g_arrived = { g_openHw };
            } else {
                g_arrived = arrived;
            }
            show = !g_arrived.empty();
            if (show) g_openUntil = 0;
        }
    }
    if (HWND w = g_window; w && show) PostMessageW(w, WM_ARRIVED, 0, 0);
}

// Адрес телефона из ответа «adb mdns services». Пусто, если телефон себя не объявил.
std::wstring FindService(const std::string& services, const std::string& hw) {
    constexpr std::string_view kType = "_adb-tls-connect._tcp";
    for (size_t at = 0; at < services.size();) {
        const size_t end = std::min(services.find('\n', at), services.size());
        const std::string line = services.substr(at, end - at);
        at = end + 1;
        const size_t type = line.find(kType);
        if (!line.starts_with("adb-" + hw + "-") || type == std::string::npos) continue;
        std::string address = line.substr(type + kType.size());
        const size_t from = address.find_first_not_of(". \t"), to = address.find_last_not_of(" \t\r");
        if (from != std::string::npos) return Wide(address.substr(from, to - from + 1));
    }
    return {};
}

// Сразу после сканирования: не ждём, пока adb найдёт телефон сам.
void ConnectPaired(const std::string& hw) {
    std::string output;
    for (int i = 0; i < 12 && !Quitting(); i++) {
        Poll();
        {
            std::lock_guard lock(g_lock);
            if (g_openUntil == 0) return;  // нашёлся, экран уже открывается
        }
        if (!hw.empty()) {
            Run(Adb(), { L"mdns", L"services" }, output, 5000);
            if (const std::wstring address = FindService(output, hw); !address.empty()) Run(Adb(), { L"connect", address }, output, 6000);
        }
        Sleep(700);
    }
    if (!Quitting()) Say(L"Телефон связан, но не отвечает. Проверьте, что он в той же сети Wi-Fi и отладка включена", true);
}

// Возвращает на связь знакомые телефоны. Отдельный поток: недоступный адрес отвечает долго.
void Reconnector() {
    std::string output;
    for (;;) {
        {
            std::unique_lock lock(g_lock);
            if (g_wake.wait_for(lock, std::chrono::seconds(8), [] { return g_quit; })) return;
            if (!g_ready) continue;
        }
        std::vector<Phone> phones;
        {
            std::lock_guard lock(g_lock);
            phones = g_phones;
        }
        std::string services;
        for (const Saved& s : SavedPhones()) {
            const bool away = std::any_of(phones.begin(), phones.end(), [&](const Phone& p) { return p.hw == s.hw && p.state == "saved"; });
            if (!away || Forgotten(s.hw)) continue;
            // Связанные по QR-коду телефоны adb обычно находит сам, это запасной путь.
            if (services.empty()) Run(Adb(), { L"mdns", L"services" }, services, 5000);
            if (const std::wstring found = FindService(services, s.hw); !found.empty()) {
                Run(Adb(), { L"connect", found }, output, 6000);
            } else if (!s.address.empty()) {
                Run(Adb(), { L"connect", s.address }, output, 4000);
            }
            if (Quitting()) return;
        }
    }
}

void Forget(const Phone& phone) {
    Remember(L"forgotten", Wide(phone.hw).c_str(), L"1");
    Remember(L"phones", Wide(phone.hw).c_str(), nullptr);
    std::string output;
    if (phone.state == "device") Run(Adb(), { L"disconnect", Wide(phone.serial) }, output, 5000);
    Poll();
    Say(L"Телефон забыт. Чтобы вернуть его, подключите снова по QR-коду или кабелем");
}

// ---------------------------------------------------------------- QR-код

// adb печатает код полублоками: один символ это два модуля друг над другом.
Matrix ParseQr(const std::string& output) {
    Matrix rows;
    size_t at = 0;
    while (at < output.size()) {
        size_t end = output.find('\n', at);
        if (end == std::string::npos) break;  // строка ещё не дочитана
        const std::wstring line = Wide(output.substr(at, end - at));
        at = end + 1;
        std::vector<bool> top, bottom;
        bool only = true;
        for (size_t i = 0; i < line.size() && only; i++) {
            const wchar_t c = line[i];
            if (c == 0x1B) {
                while (i < line.size() && line[i] != L'm') i++;
            } else if (c == 0x2588 || c == 0x2580 || c == 0x2584 || c == L' ') {
                top.push_back(c != 0x2588 && c != 0x2580);
                bottom.push_back(c != 0x2588 && c != 0x2584);
            } else if (c != L'\r') {
                only = false;
            }
        }
        if (!only || top.size() < 21 || line.find(0x2588) == std::wstring::npos) continue;
        rows.push_back(top);
        rows.push_back(bottom);
    }
    // Поля вокруг кода рисуем сами.
    size_t first = rows.size(), last = 0, left = 1000, right = 0;
    for (size_t y = 0; y < rows.size(); y++)
        for (size_t x = 0; x < rows[y].size(); x++)
            if (rows[y][x]) {
                first = std::min(first, y);
                last = y;
                left = std::min(left, x);
                right = std::max(right, x);
            }
    Matrix code;
    for (size_t y = first; y < rows.size() && y <= last; y++) {
        if (rows[y].size() <= right) return {};
        code.emplace_back(rows[y].begin() + left, rows[y].begin() + right + 1);
    }
    const bool square = code.size() >= 21 && code.size() == code[0].size() && (code.size() - 17) % 4 == 0;
    return square ? code : Matrix{};
}

void StopQr() {
    std::lock_guard lock(g_lock);
    g_qrWanted = false;
    g_qr.clear();
    if (g_qrProcess) TerminateProcess(g_qrProcess, 1);
}

// Показывает код, пока телефон его не отсканирует. Само сопряжение выполняет adb.
void StartQr() {
    {
        std::lock_guard lock(g_lock);
        if (g_qrWanted || g_quit) return;
        g_qrWanted = true;
    }
    std::thread([] {
        for (int failures = 0; failures < 3;) {
            Child child;
            {
                std::lock_guard lock(g_lock);
                if (!g_qrWanted || g_quit || g_qrProcess) return;
                if (!Start(Adb(), { L"pair", L"--qr" }, child)) break;
                g_qrProcess = child.process;
            }
            std::string output;
            char buffer[4096];
            DWORD got = 0;
            while (ReadFile(child.output, buffer, sizeof buffer, &got, nullptr) && got) {
                if (output.size() < (64u << 10)) output.append(buffer, got);
                Matrix code = ParseQr(output);
                std::lock_guard lock(g_lock);
                if (g_qrWanted && !code.empty() && output.find("Waiting") != std::string::npos && g_qr != code) {
                    g_qr = std::move(code);
                    Refresh();
                }
            }
            WaitForSingleObject(child.process, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(child.process, &code);
            CloseHandle(child.output);
            {
                std::lock_guard lock(g_lock);
                g_qrProcess = nullptr;
                CloseHandle(child.process);
                g_qr.clear();
                if (!g_qrWanted || g_quit) return;
                if (code == 0) g_qrWanted = false;
            }
            if (code == 0) {
                WritePrivateProfileStringW(L"forgotten", nullptr, nullptr, MemoryFile().c_str());
                // Ответ вида «Successfully paired to 192.168.1.5:37123 [guid=adb-СЕРИЙНЫЙ-aBcDeF]».
                std::string hw;
                if (const size_t guid = output.find("guid=adb-"); guid != std::string::npos) {
                    hw = output.substr(guid + 9, output.find(']', guid) - guid - 9);
                    hw = hw.substr(0, hw.rfind('-'));
                }
                {
                    std::lock_guard lock(g_lock);
                    g_openHw = hw;
                    g_openUntil = GetTickCount64() + 60000;
                }
                Say(L"Телефон связан, открываю экран");
                if (HWND w = g_window) PostMessageW(w, WM_PAIRED, 0, 0);
                Post([hw] { ConnectPaired(hw); });
                return;
            }
            failures++;
            Refresh();
        }
        std::lock_guard lock(g_lock);
        g_qrWanted = false;
        PostMessageW(g_window, WM_REFRESH, 0, 0);
    }).detach();
}

// ---------------------------------------------------------------- Экран

std::wstring LastError(const std::string& output) {
    std::wstring found;
    size_t at = 0;
    while (at < output.size()) {
        size_t end = output.find('\n', at);
        if (end == std::string::npos) end = output.size();
        const std::string line = output.substr(at, end - at);
        if (line.starts_with("ERROR: ")) found = Wide(line.substr(7));
        at = end + 1;
    }
    while (!found.empty() && iswspace(found.back())) found.pop_back();
    return found;
}

// Окно телефона живёт в своём процессе, следим за ним из отдельного потока.
void OpenScreen(const Phone& phone, const Options& o) {
    {
        std::lock_guard lock(g_lock);
        if (g_quit || g_sessions.contains(phone.serial)) return;
        g_sessions[phone.serial] = nullptr;
    }
    std::vector<std::wstring> args = { L"--serial=" + Wide(phone.serial), L"--window-title=" + phone.name };
    if (o.quality == 0) args.insert(args.end(), { L"--video-bit-rate=16M" });
    if (o.quality == 1) args.insert(args.end(), { L"--max-size=1600", L"--video-bit-rate=8M", L"--max-fps=60" });
    if (o.quality == 2) args.insert(args.end(), { L"--max-size=1024", L"--video-bit-rate=3M", L"--max-fps=30" });
    if (!o.sound) args.push_back(L"--no-audio");
    if (o.dark) args.push_back(L"--turn-screen-off");
    if (o.top) args.push_back(L"--always-on-top");
    if (!phone.wifi) args.push_back(L"--stay-awake");

    Child child;
    if (!Start(EngineDir() + L"\\scrcpy.exe", args, child)) {
        {
            std::lock_guard lock(g_lock);
            g_sessions.erase(phone.serial);
        }
        Say(L"Не удалось открыть экран. Возможно, движок заблокировал антивирус", true);
        return;
    }
    {
        std::lock_guard lock(g_lock);
        g_sessions[phone.serial] = child.process;
    }
    Say(L"Открываю экран: " + phone.name);
    std::thread([phone, child] {
        std::string output;
        char buffer[4096];
        DWORD got = 0;
        while (ReadFile(child.output, buffer, sizeof buffer, &got, nullptr) && got) {
            if (output.size() < (256u << 10)) output.append(buffer, got);
        }
        WaitForSingleObject(child.process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(child.process, &code);
        ColertLog(L"%ls", Wide(output).c_str());
        {
            std::lock_guard lock(g_lock);
            g_sessions.erase(phone.serial);
            if (g_quit) code = 0;
        }
        CloseHandle(child.output);
        CloseHandle(child.process);
        if (code == 0) {
            Say(L"Готово");
        } else if (code == 2) {  // так scrcpy сообщает об обрыве связи
            Say(L"Связь с телефоном прервалась", true);
        } else {
            const std::wstring why = LastError(output);
            Say(why.empty() ? L"Экран не открылся. Подробности в консоли Colert" : L"Экран не открылся: " + why, true);
        }
        Refresh();
    }).detach();
    Refresh();
}

// Находит адрес телефона в локальной сети и переключает его на Wi-Fi.
void SwitchToWifi(const Phone& phone) {
    const std::wstring serial = Wide(phone.serial);
    std::string output;
    Say(L"Перехожу на Wi-Fi");
    Run(Adb(), { L"-s", serial, L"shell", L"ip", L"-f", L"inet", L"addr", L"show", L"wlan0" }, output, 10000);
    const size_t at = output.find("inet ");
    const std::string ip = at == std::string::npos ? "" : output.substr(at + 5, output.find_first_of("/ \r\n", at + 5) - at - 5);
    if (ip.empty() || ip.find_first_not_of("0123456789.") != std::string::npos) {
        return Say(L"Телефон не подключён к Wi-Fi. Подключите его к той же сети, что и компьютер", true);
    }
    if (Run(Adb(), { L"-s", serial, L"tcpip", L"5555" }, output, 10000) != 0) {
        return Say(L"Телефон отказался переходить на Wi-Fi", true);
    }
    // adb на телефоне перезапускается, даём ему время.
    for (int i = 0; i < 6 && !Quitting(); i++) {
        Sleep(1000);
        Run(Adb(), { L"connect", Wide(ip) + L":5555" }, output, 8000);
        if (output.find("connected to") != std::string::npos) {
            Poll();
            return Say(L"Подключено по Wi-Fi, кабель можно отключить. Телефон запомнен");
        }
    }
    Say(L"Не удалось подключиться по Wi-Fi. Проверьте, что телефон и компьютер в одной сети", true);
}

std::wstring Trim(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}

void ConnectAddress(std::wstring address, const std::wstring& code) {
    const bool ok = !address.empty() && address.find_first_not_of(L"0123456789.:abcdefABCDEF[]") == std::wstring::npos;
    if (!ok) return Say(L"Введите адрес телефона, например 192.168.1.5:37123", true);
    std::string output;
    if (!code.empty()) {
        if (code.size() != 6 || code.find_first_not_of(L"0123456789") != std::wstring::npos)
            return Say(L"Код состоит из шести цифр", true);
        Say(L"Связываю с телефоном");
        Run(Adb(), { L"pair", address, code }, output, 20000);
        if (output.find("Successfully paired") == std::string::npos)
            return Say(L"Не получилось. Проверьте адрес и код: они меняются при каждом открытии окна", true);
        WritePrivateProfileStringW(L"forgotten", nullptr, nullptr, MemoryFile().c_str());
        // После связывания adb обычно находит телефон сам.
        for (int i = 0; i < 5 && !Quitting(); i++) {
            Sleep(1000);
            Poll();
            std::lock_guard lock(g_lock);
            if (std::any_of(g_phones.begin(), g_phones.end(), [](const Phone& p) { return p.wifi && p.state == "device"; })) {
                if (HWND w = g_window) PostMessageW(w, WM_PAIRED, 0, 0);
                return;
            }
        }
        return Say(L"Связано. Теперь введите адрес со страницы «Отладка по Wi-Fi», а код оставьте пустым");
    }
    if (address.find(L':') == std::wstring::npos) address += L":5555";
    Say(L"Подключаюсь");
    Run(Adb(), { L"connect", address }, output, 15000);
    if (output.find("connected to") == std::string::npos)
        return Say(L"Телефон не отвечает. Проверьте адрес и что вы в одной сети", true);
    Poll();
    Say(L"Подключено по Wi-Fi, телефон запомнен");
    if (HWND w = g_window) PostMessageW(w, WM_PAIRED, 0, 0);
}

void Worker() {
    ULONGLONG retry = 0;
    for (;;) {
        std::function<void()> task;
        bool ready;
        {
            std::unique_lock lock(g_lock);
            g_wake.wait_for(lock, std::chrono::seconds(2), [] { return g_quit || !g_tasks.empty(); });
            if (g_quit) break;
            if (!g_tasks.empty()) {
                task = std::move(g_tasks.front());
                g_tasks.pop_front();
            }
            ready = g_ready;
        }
        if (task) {
            task();
        } else if (ready) {
            Poll();
        } else if (GetTickCount64() >= retry) {
            if (PrepareEngine()) {
                Say(L"Ищу телефоны");
                Poll();
            }
            retry = GetTickCount64() + 60000;
        }
    }
}

// ---------------------------------------------------------------- Окно

constexpr COLORREF kGround = RGB(0x15, 0x18, 0x1C), kCard = RGB(0x1D, 0x21, 0x26), kRaised = RGB(0x2A, 0x30, 0x37),
                   kLine = RGB(0x3A, 0x42, 0x4A), kText = RGB(0xED, 0xEE, 0xEA), kMuted = RGB(0x9D, 0xA5, 0xAC),
                   kAccent = RGB(0xF4, 0xA6, 0x3C), kOnAccent = RGB(0x1D, 0x14, 0x05), kGood = RGB(0x6C, 0xC7, 0x9A),
                   kBad = RGB(0xF0, 0x83, 0x77);
constexpr int kWidth = 460, kHeight = 628;

enum Id { kList = 100, kOpen, kWifi, kQuality0, kQuality1, kQuality2, kSound, kDark, kTop, kToQr, kToCode, kAddress, kCode, kConnect, kBack };
enum class Page { Main, Qr, Code };

struct Ui {
    int dpi = 96;
    HFONT text = nullptr, small = nullptr, strong = nullptr, title = nullptr;
    HBRUSH ground = CreateSolidBrush(kGround), card = CreateSolidBrush(kCard);
    HWND hot = nullptr;
    Page page = Page::Main;
    Matrix qr;
    bool qrBroken = false;
    Options options;
    std::vector<Phone> phones;
    std::wstring status;
    bool bad = false, ready = false;
} g_ui;

int S(int v) { return MulDiv(v, g_ui.dpi, 96); }
HWND Item(int id) { return GetDlgItem(g_window, id); }

HFONT Font(int size, int weight) {
    return CreateFontW(-S(size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

void Text(HDC dc, const std::wstring& text, RECT area, HFONT font, COLORREF color, UINT how) {
    SelectObject(dc, font);
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &area, how | DT_NOPREFIX);
}

RECT Box(int x, int y, int w, int h) { return { S(x), S(y), S(x + w), S(y + h) }; }

void Round(HDC dc, const RECT& r, COLORREF fill, COLORREF line) {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, line);
    HGDIOBJ b = SelectObject(dc, brush), p = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, S(12), S(12));
    SelectObject(dc, b);
    SelectObject(dc, p);
    DeleteObject(brush);
    DeleteObject(pen);
}

void MakeFonts() {
    for (HFONT f : { g_ui.text, g_ui.small, g_ui.strong, g_ui.title })
        if (f) DeleteObject(f);
    g_ui.text = Font(14, FW_NORMAL);
    g_ui.small = Font(12, FW_NORMAL);
    g_ui.strong = Font(14, FW_SEMIBOLD);
    g_ui.title = Font(22, FW_SEMIBOLD);
}

struct Place {
    int id, x, y, w, h;
    Page page;
};

constexpr Place kPlaces[] = {
    { kList, 24, 92, 412, 132, Page::Main },      { kOpen, 24, 236, 202, 38, Page::Main },
    { kWifi, 234, 236, 202, 38, Page::Main },     { kQuality0, 24, 318, 132, 34, Page::Main },
    { kQuality1, 164, 318, 132, 34, Page::Main }, { kQuality2, 304, 318, 132, 34, Page::Main },
    { kSound, 24, 362, 412, 28, Page::Main },     { kDark, 24, 392, 412, 28, Page::Main },
    { kTop, 24, 422, 412, 28, Page::Main },       { kToQr, 24, 496, 412, 38, Page::Main },
    { kToCode, 24, 542, 412, 34, Page::Main },    { kAddress, 34, 285, 172, 20, Page::Code },
    { kCode, 234, 285, 72, 20, Page::Code },      { kConnect, 324, 276, 112, 38, Page::Code },
    { kBack, 24, 570, 412, 34, Page::Qr },
};

bool Shown(const Place& p) { return p.id == kBack ? g_ui.page != Page::Main : p.page == g_ui.page; }

void Layout() {
    for (const Place& p : kPlaces)
        SetWindowPos(Item(p.id), nullptr, S(p.x), S(p.y), S(p.w), S(p.h), SWP_NOZORDER | SWP_NOACTIVATE);
    for (int id : { kAddress, kCode }) SendMessageW(Item(id), WM_SETFONT, reinterpret_cast<WPARAM>(g_ui.text), TRUE);
    SendMessageW(Item(kList), LB_SETITEMHEIGHT, 0, S(44));
    InvalidateRect(g_window, nullptr, TRUE);
}

const Phone* Selected() {
    const LRESULT i = SendMessageW(Item(kList), LB_GETCURSEL, 0, 0);
    return i >= 0 && i < static_cast<LRESULT>(g_ui.phones.size()) ? &g_ui.phones[i] : nullptr;
}

bool IsOpen(const Phone& p) {
    std::lock_guard lock(g_lock);
    return g_sessions.contains(p.serial);
}

void UpdateButtons() {
    const Phone* p = Selected();
    const bool usable = p && p->state == "device";
    EnableWindow(Item(kOpen), usable && !IsOpen(*p));
    const bool forget = p && p->wifi;
    const wchar_t* second = forget ? L"Забыть телефон" : L"Перейти на Wi-Fi";
    wchar_t now[64];
    GetWindowTextW(Item(kWifi), now, 64);
    if (wcscmp(now, second) != 0) SetWindowTextW(Item(kWifi), second);
    EnableWindow(Item(kWifi), forget || usable);
    for (int id : { kConnect, kToQr, kToCode }) EnableWindow(Item(id), g_ui.ready);
    for (const Place& place : kPlaces)
        ShowWindow(Item(place.id), Shown(place) && (place.id != kList || !g_ui.phones.empty()) ? SW_SHOWNA : SW_HIDE);
}

void Go(Page page) {
    if (g_ui.page == Page::Qr && page != Page::Qr) StopQr();
    g_ui.page = page;
    g_ui.qr.clear();
    if (page == Page::Qr) StartQr();
    UpdateButtons();
    SetFocus(Item(page == Page::Main ? kList : page == Page::Code ? kAddress : kBack));
    InvalidateRect(g_window, nullptr, TRUE);
}

void Reload() {
    std::vector<Phone> phones;
    {
        std::lock_guard lock(g_lock);
        phones = g_phones;
        g_ui.status = g_status;
        g_ui.bad = g_statusBad;
        g_ui.ready = g_ready;
        g_ui.qr = g_qr;
        g_ui.qrBroken = !g_qrWanted;
    }
    HWND list = Item(kList);
    if (phones != g_ui.phones) {
        const Phone* before = Selected();
        const std::string serial = before ? before->serial : "";
        g_ui.phones = phones;
        SendMessageW(list, LB_RESETCONTENT, 0, 0);
        int select = 0;
        for (size_t i = 0; i < phones.size(); i++) {
            SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(phones[i].name.c_str()));
            if (phones[i].serial == serial) select = static_cast<int>(i);
        }
        if (!phones.empty()) SendMessageW(list, LB_SETCURSEL, select, 0);
    }
    UpdateButtons();
    InvalidateRect(g_window, nullptr, FALSE);
    InvalidateRect(list, nullptr, FALSE);
}

void Paragraph(HDC dc, const wchar_t* text, int y, int h, bool muted = true) {
    Text(dc, text, Box(24, y, 412, h), g_ui.text, muted ? kMuted : kText, DT_LEFT | DT_WORDBREAK);
}

void PaintQr(HDC dc) {
    Text(dc, L"Подключить по QR-коду", Box(24, 92, 412, 24), g_ui.strong, kText, DT_LEFT | DT_SINGLELINE);
    Text(dc, L"Не сканируйте обычной камерой: телефон отключится от вашего Wi-Fi.", Box(24, 118, 412, 20), g_ui.small, kAccent,
         DT_LEFT | DT_SINGLELINE);
    Paragraph(dc, L"1. На телефоне: «Настройки», «Для разработчиков».\n"
                  L"2. Нажмите на слова «Отладка по Wi-Fi» и включите её.\n"
                  L"3. «Подключить с помощью QR-кода», наведите на код.\n"
                  L"Экран откроется сам.", 142, 84);
    const RECT card = Box(100, 236, 260, 260);
    if (g_ui.qr.empty()) {
        Round(dc, card, kCard, kCard);
        Text(dc, g_ui.qrBroken ? L"Код не создался.\nВернитесь назад и попробуйте снова" : L"Готовлю код", Box(110, 340, 240, 60),
             g_ui.text, kMuted, DT_CENTER | DT_WORDBREAK);
    } else {
        Round(dc, card, RGB(255, 255, 255), RGB(255, 255, 255));
        const int count = static_cast<int>(g_ui.qr.size()), side = card.right - card.left;
        const int module = side / (count + 8);  // четыре светлых модуля по краям требует стандарт
        const int x0 = card.left + (side - module * count) / 2, y0 = card.top + (side - module * count) / 2;
        HBRUSH black = CreateSolidBrush(0);
        for (int y = 0; y < count; y++)
            for (int x = 0; x < count; x++)
                if (g_ui.qr[y][x]) {
                    const RECT r = { x0 + x * module, y0 + y * module, x0 + (x + 1) * module, y0 + (y + 1) * module };
                    FillRect(dc, &r, black);
                }
        DeleteObject(black);
    }
    Text(dc, L"Телефон и компьютер должны быть в одной сети. Код нужен один раз, потом телефон подключается сам. Если Windows спросит, можно ли adb работать в сети, разрешите.",
         Box(24, 506, 412, 56), g_ui.small, kMuted, DT_LEFT | DT_WORDBREAK);
}

void PaintCode(HDC dc) {
    Text(dc, L"Подключить по коду из шести цифр", Box(24, 92, 412, 24), g_ui.strong, kText, DT_LEFT | DT_SINGLELINE);
    Paragraph(dc, L"Подойдёт, если камера не читает QR-код. На телефоне: «Для разработчиков», «Отладка по Wi-Fi», "
                  L"«Подключить с помощью кода». Перепишите сюда адрес с портом и код.\n\n"
                  L"Если телефон уже связан, оставьте код пустым.", 118, 130);
    Text(dc, L"Адрес и порт", Box(24, 256, 180, 18), g_ui.small, kMuted, DT_LEFT | DT_SINGLELINE);
    Text(dc, L"Код", Box(224, 256, 90, 18), g_ui.small, kMuted, DT_LEFT | DT_SINGLELINE);
    Round(dc, Box(24, 276, 192, 38), kCard, GetFocus() == Item(kAddress) ? kAccent : kLine);
    Round(dc, Box(224, 276, 92, 38), kCard, GetFocus() == Item(kCode) ? kAccent : kLine);
}

void Paint(HDC dc) {
    RECT all;
    GetClientRect(g_window, &all);
    FillRect(dc, &all, g_ui.ground);
    Text(dc, L"Трансляция экрана на PC", Box(24, 18, 412, 32), g_ui.title, kText, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    Text(dc, g_ui.status, Box(24, 52, 412, 34), g_ui.small, g_ui.bad ? kBad : kMuted, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
    if (g_ui.page == Page::Qr) return PaintQr(dc);
    if (g_ui.page == Page::Code) return PaintCode(dc);
    if (g_ui.phones.empty()) {
        Round(dc, Box(24, 92, 412, 132), kCard, kCard);
        const wchar_t* help = L"Без кабеля: нажмите «Подключить по QR-коду» внизу.\n\n"
                              L"С кабелем: включите на телефоне «Отладку по USB», подключите его и разрешите отладку на экране.\n\n"
                              L"Телефон запомнится и дальше будет появляться здесь сам.";
        Text(dc, help, Box(40, 104, 380, 116), g_ui.text, kMuted, DT_LEFT | DT_WORDBREAK);
    }
    Text(dc, L"Качество", Box(24, 290, 412, 22), g_ui.strong, kText, DT_LEFT | DT_SINGLELINE);
    Text(dc, L"Новый телефон", Box(24, 468, 412, 22), g_ui.strong, kText, DT_LEFT | DT_SINGLELINE);
    Text(dc, L"Работает на движке scrcpy, автор Romain Vimont.", Box(24, 594, 412, 20), g_ui.small, kMuted, DT_LEFT | DT_SINGLELINE);
}

void DrawPhone(const DRAWITEMSTRUCT& d) {
    if (d.itemID >= g_ui.phones.size()) return;
    const Phone& p = g_ui.phones[d.itemID];
    FillRect(d.hDC, &d.rcItem, g_ui.ground);
    RECT r = d.rcItem;
    r.bottom -= S(4);
    const bool on = d.itemState & ODS_SELECTED;
    Round(d.hDC, r, on ? kRaised : kCard, on && (d.itemState & ODS_FOCUS) ? kAccent : on ? kRaised : kCard);
    RECT name = r;
    name.left += S(16);
    name.right -= S(12);
    name.top += S(3);
    name.bottom = name.top + S(19);
    Text(d.hDC, p.name, name, g_ui.strong, kText, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    OffsetRect(&name, 0, S(17));
    const bool good = p.state == "device";
    Text(d.hDC, StateText(p, IsOpen(p)), name, g_ui.small, good ? kGood : p.state == "saved" ? kMuted : kBad, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
}

bool Checked(int id) {
    const Options& o = g_ui.options;
    return id == kSound ? o.sound : id == kDark ? o.dark : id == kTop ? o.top : id == kQuality0 + o.quality;
}

void DrawButton(const DRAWITEMSTRUCT& d) {
    const int id = static_cast<int>(d.CtlID);
    wchar_t text[96];
    GetWindowTextW(d.hwndItem, text, 96);
    FillRect(d.hDC, &d.rcItem, g_ui.ground);
    const bool off = d.itemState & ODS_DISABLED, focus = (d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT),
               hot = g_ui.hot == d.hwndItem && !off;
    RECT r = d.rcItem;
    if (id == kSound || id == kDark || id == kTop) {
        const int side = S(18), top = (r.bottom - side) / 2;
        const RECT box = { 0, top, side, top + side };
        const bool on = Checked(id);
        Round(d.hDC, box, on ? kAccent : kCard, focus ? kText : on ? kAccent : hot ? kMuted : kLine);
        if (on) {
            HPEN pen = CreatePen(PS_SOLID, std::max(2, S(2)), kOnAccent);
            HGDIOBJ old = SelectObject(d.hDC, pen);
            MoveToEx(d.hDC, S(4), top + S(9), nullptr);
            LineTo(d.hDC, S(8), top + S(13));
            LineTo(d.hDC, S(14), top + S(5));
            SelectObject(d.hDC, old);
            DeleteObject(pen);
        }
        r.left = side + S(10);
        return Text(d.hDC, text, r, g_ui.text, kText, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    }
    const bool choice = id >= kQuality0 && id <= kQuality2, main = (id == kOpen || id == kConnect) && !off;
    const bool on = choice && Checked(id);
    const COLORREF fill = main ? kAccent : choice && !on ? kGround : kRaised;
    const COLORREF line = focus ? kText : on ? kAccent : hot ? kMuted : choice ? kLine : fill;
    Round(d.hDC, r, fill, line);
    Text(d.hDC, text, r, main ? g_ui.strong : g_ui.text, off ? kMuted : main ? kOnAccent : kText, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

LRESULT CALLBACK ButtonProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_MOUSEMOVE && g_ui.hot != h) {
        g_ui.hot = h;
        TRACKMOUSEEVENT track{ sizeof track, TME_LEAVE, h, 0 };
        TrackMouseEvent(&track);
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_MOUSELEAVE) {
        g_ui.hot = nullptr;
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_LBUTTONDBLCLK) {
        m = WM_LBUTTONDOWN;  // быстрые щелчки не должны теряться
    }
    return DefSubclassProc(h, m, w, l);
}

std::wstring EditText(int id) {
    wchar_t text[96];
    GetWindowTextW(Item(id), text, 96);
    return Trim(text);
}

void SaveOptions() {
    const Options& o = g_ui.options;
    const std::wstring quality = std::to_wstring(o.quality);
    Remember(L"options", L"quality", quality.c_str());
    Remember(L"options", L"sound", o.sound ? L"1" : L"0");
    Remember(L"options", L"dark", o.dark ? L"1" : L"0");
    Remember(L"options", L"top", o.top ? L"1" : L"0");
}

void LoadOptions() {
    Options& o = g_ui.options;
    const std::wstring quality = Recall(L"options", L"quality", L"1");
    o.quality = quality == L"0" ? 0 : quality == L"2" ? 2 : 1;
    o.sound = Recall(L"options", L"sound", L"1") == L"1";
    o.dark = Recall(L"options", L"dark") == L"1";
    o.top = Recall(L"options", L"top") == L"1";
}

void OpenSelected() {
    const Phone* p = Selected();
    if (!p || p->state != "device" || IsOpen(*p)) return;
    Post([phone = *p, options = g_ui.options] { OpenScreen(phone, options); });
}

void Command(int id, int code) {
    if (id == kList) {
        if (code == LBN_SELCHANGE) UpdateButtons();
        if (code == LBN_DBLCLK) OpenSelected();
        return;
    }
    if (id == kAddress || id == kCode) {
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) InvalidateRect(g_window, nullptr, FALSE);
        return;
    }
    if (code != BN_CLICKED) return;
    Options& o = g_ui.options;
    switch (id) {
        case kOpen: return OpenSelected();
        case kWifi:
            if (const Phone* p = Selected()) Post([phone = *p] { phone.wifi ? Forget(phone) : SwitchToWifi(phone); });
            return;
        case kToQr: return Go(Page::Qr);
        case kToCode: return Go(Page::Code);
        case kBack: return Go(Page::Main);
        case kConnect: return Post([a = EditText(kAddress), c = EditText(kCode)] { ConnectAddress(a, c); });
        case kSound: o.sound = !o.sound; break;
        case kDark: o.dark = !o.dark; break;
        case kTop: o.top = !o.top; break;
        case kQuality0:
        case kQuality1:
        case kQuality2: o.quality = id - kQuality0; break;
    }
    SaveOptions();
    for (int i = kQuality0; i <= kTop; i++) InvalidateRect(Item(i), nullptr, FALSE);
}

void Resize(HWND window) {
    RECT r = { 0, 0, S(kWidth), S(kHeight) };
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0, g_ui.dpi);
    const int width = r.right - r.left, height = r.bottom - r.top;
    // По центру экрана, но так, чтобы заголовок не ушёл за верхний край.
    MONITORINFO screen{ sizeof screen };
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &screen);
    const RECT& area = screen.rcWork;
    const int x = area.left + (area.right - area.left - width) / 2, y = area.top + (area.bottom - area.top - height) / 2;
    SetWindowPos(window, nullptr, x, std::max<int>(y, area.top), width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK WindowProc(HWND window, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_REFRESH:
            Reload();
            return 0;
        case WM_ARRIVED: {
            Reload();
            std::vector<std::string> arrived;
            {
                std::lock_guard lock(g_lock);
                arrived.swap(g_arrived);
            }
            for (const Phone& p : g_ui.phones)
                if (p.state == "device" && std::find(arrived.begin(), arrived.end(), p.hw) != arrived.end())
                    Post([phone = p, options = g_ui.options] { OpenScreen(phone, options); });
            return 0;
        }
        case WM_SHOW:
            ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(window);
            return 0;
        case WM_PAIRED:
            Go(Page::Main);
            return 0;
        case WM_COMMAND:
            Command(LOWORD(w), HIWORD(w));
            return 0;
        case WM_MEASUREITEM:
            reinterpret_cast<MEASUREITEMSTRUCT*>(l)->itemHeight = S(44);
            return TRUE;
        case WM_DRAWITEM: {
            const auto& d = *reinterpret_cast<DRAWITEMSTRUCT*>(l);
            d.CtlID == kList ? DrawPhone(d) : DrawButton(d);
            return TRUE;
        }
        case WM_CTLCOLOREDIT:
            SetTextColor(reinterpret_cast<HDC>(w), kText);
            SetBkColor(reinterpret_cast<HDC>(w), kCard);
            return reinterpret_cast<LRESULT>(g_ui.card);
        case WM_CTLCOLORLISTBOX: return reinterpret_cast<LRESULT>(g_ui.ground);
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC screen = BeginPaint(window, &ps);
            RECT r;
            GetClientRect(window, &r);
            HDC dc = CreateCompatibleDC(screen);
            HBITMAP bitmap = CreateCompatibleBitmap(screen, r.right, r.bottom);
            HGDIOBJ old = SelectObject(dc, bitmap);
            Paint(dc);
            BitBlt(screen, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
            SelectObject(dc, old);
            DeleteObject(bitmap);
            DeleteDC(dc);
            EndPaint(window, &ps);
            return 0;
        }
        case WM_DPICHANGED: {
            g_ui.dpi = HIWORD(w);
            const RECT& r = *reinterpret_cast<RECT*>(l);
            SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            MakeFonts();
            Layout();
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, m, w, l);
}

void CreateControls(HINSTANCE inst) {
    auto add = [&](const wchar_t* type, const wchar_t* text, DWORD style, int id) {
        HWND h = CreateWindowExW(0, type, text, WS_CHILD | WS_TABSTOP | style, 0, 0, 0, 0, g_window,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        if (type[0] == L'B') SetWindowSubclass(h, ButtonProc, 1, 0);
        return h;
    };
    constexpr DWORD button = WS_VISIBLE | BS_OWNERDRAW;
    HWND list = add(L"LISTBOX", L"", LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL, kList);
    SetWindowTheme(list, L"DarkMode_Explorer", nullptr);  // тёмная полоса прокрутки
    add(L"BUTTON", L"Показать экран", button, kOpen);
    add(L"BUTTON", L"Перейти на Wi-Fi", button, kWifi);
    add(L"BUTTON", L"Лучшее", button, kQuality0);
    add(L"BUTTON", L"Обычное", button, kQuality1);
    add(L"BUTTON", L"Для слабой сети", button, kQuality2);
    add(L"BUTTON", L"Звук телефона на компьютере", button, kSound);
    add(L"BUTTON", L"Погасить экран телефона", button, kDark);
    add(L"BUTTON", L"Держать окно телефона поверх других", button, kTop);
    add(L"BUTTON", L"Подключить по QR-коду", button, kToQr);
    add(L"BUTTON", L"По коду из 6 цифр", button, kToCode);
    add(L"EDIT", L"", ES_AUTOHSCROLL, kAddress);
    SendMessageW(add(L"EDIT", L"", ES_AUTOHSCROLL | ES_NUMBER, kCode), EM_LIMITTEXT, 6, 0);
    add(L"BUTTON", L"Подключить", BS_OWNERDRAW, kConnect);
    add(L"BUTTON", L"Назад", BS_OWNERDRAW, kBack);
}

void UiThread(HANDLE started) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW type{};
    type.lpfnWndProc = WindowProc;
    type.hInstance = inst;
    type.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    type.lpszClassName = L"ColertAndroidScreen";
    RegisterClassW(&type);
    g_window = CreateWindowExW(0, type.lpszClassName, L"Трансляция экрана на PC (Android)", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, 10, 10, nullptr, nullptr, inst, nullptr);
    SetEvent(started);
    if (!g_window) return;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_window, 20, &dark, sizeof dark);  // тёмный заголовок
    g_ui.dpi = static_cast<int>(GetDpiForWindow(g_window));
    MakeFonts();
    LoadOptions();
    CreateControls(inst);
    Resize(g_window);
    Layout();
    Reload();
    // Первый вызов ShowWindow берёт режим из параметров процесса, а Colert запускает нас скрытыми.
    ShowWindow(g_window, SW_SHOWNORMAL);
    ShowWindow(g_window, SW_SHOWNORMAL);
    SetForegroundWindow(g_window);

    std::thread worker(Worker), reconnector(Reconnector);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_window, &message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    g_window = nullptr;
    {
        std::lock_guard lock(g_lock);
        g_quit = true;
    }
    g_wake.notify_all();
    StopQr();
    worker.join();
    reconnector.join();
    // Закрываем окна телефонов и сервер adb.
    TerminateJobObject(g_job, 0);
    ExitProcess(0);
}

}  // namespace

BOOL ColertStart() {
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!g_job || !SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) return FALSE;
    SetEnvironmentVariableW(L"ADB", Adb().c_str());  // чтобы scrcpy взял наш adb, а не случайный из PATH
    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_uiThread = std::thread(UiThread, started);
    WaitForSingleObject(started, 5000);
    CloseHandle(started);
    return g_window != nullptr;
}

// Кнопка «Показать окно» в Colert.
extern "C" __declspec(dllexport) void ColertOpen() {
    if (HWND w = g_window) PostMessageW(w, WM_SHOW, 0, 0);
}

void ColertStop() {
    if (HWND w = g_window) PostMessageW(w, WM_CLOSE, 0, 0);
    if (g_uiThread.joinable()) g_uiThread.join();
}
