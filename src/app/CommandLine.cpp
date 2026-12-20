#include "app/CommandLine.h"

#include <shellapi.h>

#include <cstdio>
#include <cwchar>
#include <regex>

#include "capture/TestSource.h"
#include "util/Strings.h"

namespace pv {
namespace {

bool ParseMode(const std::wstring& s, ModeRequest& out)
{
    // 1920x1080@60  |  1920x1080@59.94:mjpeg  |  @60  |  :yuy2
    static const std::wregex re(LR"(^(?:(\d+)x(\d+))?(?:@([\d.]+))?(?::(\w+))?$)", std::regex::icase);
    std::wsmatch m;
    if (!std::regex_match(s, m, re)) return false;
    if (m[1].matched) {
        out.width = static_cast<uint32_t>(std::stoul(m[1].str()));
        out.height = static_cast<uint32_t>(std::stoul(m[2].str()));
    }
    if (m[3].matched) out.fps = std::stod(m[3].str());
    if (m[4].matched) {
        const std::wstring f = ToLower(m[4].str());
        if (f == L"nv12") out.format = PixelFormat::NV12;
        else if (f == L"yuy2") out.format = PixelFormat::YUY2;
        else if (f == L"mjpeg" || f == L"mjpg") out.format = PixelFormat::MJPEG;
        else return false;
    }
    return true;
}

} // namespace

AppOptions ParseCommandLine()
{
    AppOptions o;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return o;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = ToLower(argv[i]);
        auto next = [&]() -> std::wstring {
            if (i + 1 < argc) return argv[++i];
            o.error = "Valeur manquante après " + Utf8(argv[i]);
            return {};
        };
        if (a == L"--list-modes") o.listModes = true;
        else if (a == L"--help" || a == L"-h" || a == L"/?") o.showHelp = true;
        else if (a == L"--vsync") o.vsync = true;
        else if (a == L"--fullscreen") o.fullscreen = true;
        else if (a == L"--stats") o.showStats = true;
        else if (a == L"--device") o.pipeline.deviceName = next();
        else if (a == L"--mode") {
            ModeRequest req;
            const std::wstring v = next();
            if (!ParseMode(v, req)) o.error = "Mode invalide: " + Utf8(v) + " (exemple: 1920x1080@60:mjpeg)";
            else o.pipeline.mode = req;
        } else if (a == L"--mjpeg-decoder") {
            const std::wstring v = ToLower(next());
            if (v == L"mf") o.pipeline.decodeMjpegWithMediaFoundation = true;
            else if (v != L"turbo") o.error = "Décodeur inconnu: " + Utf8(v) + " (turbo ou mf)";
        } else if (a == L"--test-source") {
            o.pipeline.testPattern = next();
            std::string why;
            if (!TestSource::ParsePattern(o.pipeline.testPattern, &why)) o.error = why;
        } else if (a == L"--test-fps") {
            o.pipeline.testFps = _wtof(next().c_str());
            if (o.pipeline.testFps < 10.0 || o.pipeline.testFps > 240.0) o.error = "--test-fps : de 10 à 240 images/s";
        } else if (a == L"--test-jpeg-dir") {
            o.pipeline.testJpegDir = next();
            if (o.pipeline.testPattern.empty()) o.pipeline.testPattern = L"1";
        } else if (a == L"--dump-jpeg") {
            o.pipeline.dumpJpegDir = next();
        } else if (a == L"--nettoyage") {
            const std::wstring v = ToLower(next());
            if (v == L"off" || v == L"non") o.jpegCleanup = 1;
            else if (v == L"on" || v == L"oui") o.jpegCleanup = 2;
            else o.error = "--nettoyage : on ou off";
        } else if (a == L"--test-mjpeg") {
            o.pipeline.testMjpeg = true;
        } else if (a == L"--test-mjpeg-noisy") {
            o.pipeline.testMjpegNoisy = true;
        } else if (a == L"--frame-gen") {
            const std::wstring v = ToLower(next());
            if (v == L"off" || v == L"non") o.frameGen = 1;
            else if (v == L"on" || v == L"oui" || v == L"qualite" || v == L"quality" || v == L"rife") o.frameGen = 2;
            else o.error = "Valeur inconnue pour --frame-gen: " + Utf8(v) + " (on ou off)";
        } else if (a == L"--precision") {
            const std::wstring v = ToLower(next());
            if (v == L"normale" || v == L"normal") o.precision = 1;
            else if (v == L"haute" || v == L"high") o.precision = 2;
            else o.error = "Valeur inconnue pour --precision: " + Utf8(v) + " (normale ou haute)";
        } else if (a == L"--fluidite" || a == L"--fluidité") {
            const std::wstring v = ToLower(next());
            if (v == L"normale" || v == L"normal") o.smooth = 1;
            else if (v == L"max") o.smooth = 2;
            else if (v == L"prediction" || v == L"prédiction") o.smooth = 3;
            else o.error = "Valeur inconnue pour --fluidite: " + Utf8(v) + " (prediction, normale ou max)";
        } else if (a == L"--reglages" || a == L"--réglages") {
            const std::wstring v = ToLower(next());
            static const wchar_t* const tabs[] = {L"image", L"fluidite", L"son", L"obs", L"avance"};
            for (int t = 0; t < 5; ++t)
                if (v == tabs[t]) o.settingsTab = t;
            if (o.settingsTab < 0) o.error = "Valeur inconnue pour --reglages: " + Utf8(v) + " (image, fluidite, son, obs ou avance)";
        } else if (a == L"--double30") {
            const std::wstring v = ToLower(next());
            if (v == L"on") o.double30 = 2;
            else if (v == L"off") o.double30 = 1;
            else o.error = "Valeur inconnue pour --double30: " + Utf8(v) + " (on ou off)";
        } else if (a == L"--run-seconds") {
            const std::wstring v = next();
            o.runSeconds = _wtof(v.c_str());
            if (o.runSeconds <= 0) o.error = "Durée invalide pour --run-seconds";
        } else if (a == L"--camera-install" || a == L"--camera-uninstall") {
            o.cameraCommand = a == L"--camera-install" ? AppOptions::CameraCommand::Install : AppOptions::CameraCommand::Uninstall;
            const std::wstring scope = ToLower(next());
            if (scope == L"machine") o.cameraMachine = true;
            else if (scope != L"user") o.error = "Portée inconnue: " + Utf8(scope) + " (user ou machine)";
            if (o.cameraCommand == AppOptions::CameraCommand::Install && i + 1 < argc) o.cameraName = argv[++i];
        } else {
            o.error = "Option inconnue: " + Utf8(argv[i]);
        }
    }
    LocalFree(argv);
    return o;
}

const wchar_t* HelpText()
{
    return LR"(PassView - zero-latency capture card viewer

Usage: PassView.exe [options]

  --list-modes             Liste les cartes et tous leurs modes, puis quitte
  --device <nom>           Choisit la carte (partie du nom, ex. "UGREEN")
  --mode <WxH@fps[:fmt]>   Force un mode, ex. 1920x1080@60  ou  1920x1080@60:mjpeg
  --mjpeg-decoder <turbo|mf>  Décodeur MJPEG : libjpeg-turbo (défaut) ou Media Foundation
  --vsync                  Active la VSync (désactivée par défaut = latence minimale)
  --fullscreen             Démarre en plein écran
  --stats                  Affiche l'overlay de mesure (F3) dès le démarrage
  --frame-gen <on|off>     Images générées (RIFE, +33 ms) pour cette fois : activées ou non
  --precision <normale|haute>  Précision du mouvement des images générées, pour cette fois
  --fluidite <prediction|normale|max>  Fluidité des images générées (prediction : sans délai, max : +17 ms), pour cette fois
  --double30 <on|off>      Carte à 30 images/s : 60 à l'écran avec les images générées, pour cette fois
  --reglages <onglet>      Ouvre les réglages sur un onglet : image, fluidite, son, obs ou avance
  --nettoyage <on|off>     Nettoyer la compression (cartes USB 2.0, qui envoient du JPEG), pour cette fois
  --run-seconds <N>        Mesure pendant N secondes, exporte un CSV et quitte
  --test-source <motif>    Remplace la carte par une source de test (développement) :
                           2 = jeu à 30 i/s, 1 = 60 i/s, 2,3 = 24 i/s, fixe = image fixe,
                           segments de 6 s séparés par /  (ex. 2/1/fixe/2,3)
                           --mode WxH choisit la taille, --test-mjpeg envoie du MJPEG
                           (--test-mjpeg-noisy : encodeur imparfait), --test-fps 59.93
                           son vrai rythme (60 par défaut)
  --test-jpeg-dir <dossier>  La source de test envoie ces fichiers JPEG (MJPEG d'une carte), en boucle
  --dump-jpeg <dossier>      Enregistre les 1200 premières images JPEG de la carte (20 s), pour les rejouer
  --camera-install <user|machine> [nom]
                           Installe la caméra virtuelle (user = sans droits admin)
  --camera-uninstall <user|machine>
                           Désinstalle la caméra virtuelle

Raccourcis : F3 stats · F11 / double-clic plein écran · Échap quitter le plein écran · V VSync · G images générées
)";
}

bool WriteToParentConsole(const std::wstring& text)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    const bool redirected = out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_CHAR &&
                            GetFileType(out) != FILE_TYPE_UNKNOWN;
    if (redirected) {
        // stdout piped or redirected to a file: write UTF-8.
        const std::string u = Utf8(text);
        DWORD written = 0;
        return WriteFile(out, u.data(), static_cast<DWORD>(u.size()), &written, nullptr) != FALSE;
    }
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return false;
    out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const std::wstring t = L"\r\n" + text;
    WriteConsoleW(out, t.data(), static_cast<DWORD>(t.size()), &written, nullptr);
    CloseHandle(out);
    FreeConsole();
    return true;
}

} // namespace pv
