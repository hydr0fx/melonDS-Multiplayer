/*
    Copyright 2016-2025 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include <stdlib.h>
#include <time.h>
#include <stdio.h>
#include <string.h>

#include <optional>
#include <string>

#include <QApplication>
#include <QStyle>
#include <QMessageBox>
#include <QMenuBar>
#include <QFileDialog>
#include <QFile>
#include <QDir>
#include <QInputDialog>
#include <QPainter>
#include <QKeyEvent>
#include <QMimeData>
#include <QVector>
#include <QSet>
#include <QCommandLineParser>
#include <QStandardPaths>
#include <QProcess>
#ifndef _WIN32
#include <QGuiApplication>
#include <QSocketNotifier>
#include <unistd.h>
#include <sys/socket.h>
#ifdef __APPLE__
#include <dlfcn.h>
#include <CoreFoundation/CoreFoundation.h>
#endif
#include <signal.h>
#endif
#ifdef __APPLE__
#include <objc/objc-runtime.h>
#include <objc/message.h>
#endif

#include <SDL2/SDL.h>

#include "OpenGLSupport.h"
#include "duckstation/gl/context.h"

#include "main.h"
#include "version.h"

#include "Config.h"

#include "EmuInstance.h"
#include "ArchiveUtil.h"
#include "CameraManager.h"
#include "MPInterface.h"
#include "Net.h"

#include "CLI.h"

#include "Net_PCap.h"
#include "Net_Slirp.h"
#include "NetSync.h"

using namespace melonDS;

QString* systemThemeName;


// kMaxEmuInstances is declared in main.h
QString emuDirectory;

EmuInstance* emuInstances[kMaxEmuInstances];

CameraManager* camManager[2];
bool camStarted[2];

std::optional<LibPCap> pcap;
Net net;


QElapsedTimer sysTimer;


void NetInit()
{
    Config::Table cfg = Config::GetGlobalTable();
    if (cfg.GetBool("LAN.DirectMode"))
    {
        if (!pcap)
            pcap = LibPCap::New();

        if (pcap)
        {
            std::string devicename = cfg.GetString("LAN.Device");
            std::unique_ptr<Net_PCap> netPcap = pcap->Open(devicename, [](const u8* data, int len) {
                net.RXEnqueue(data, len);
            });

            if (netPcap)
            {
                net.SetDriver(std::move(netPcap));
            }
        }
    }
    else
    {
        net.SetDriver(std::make_unique<Net_Slirp>([](const u8* data, int len) {
            net.RXEnqueue(data, len);
        }));
    }
}


bool createEmuInstance()
{
    int id = -1;
    for (int i = 0; i < kMaxEmuInstances; i++)
    {
        if (!emuInstances[i])
        {
            id = i;
            break;
        }
    }

    if (id == -1)
        return false;

    auto inst = new EmuInstance(id);
    emuInstances[id] = inst;

    return true;
}

void deleteEmuInstance(int id)
{
    auto inst = emuInstances[id];
    if (!inst) return;

    delete inst;
    emuInstances[id] = nullptr;
}

void deleteAllEmuInstances(int first)
{
    for (int i = first; i < kMaxEmuInstances; i++)
        deleteEmuInstance(i);
}

int numEmuInstances()
{
    int ret = 0;

    for (int i = 0; i < kMaxEmuInstances; i++)
    {
        if (emuInstances[i])
            ret++;
    }

    return ret;
}


void broadcastInstanceCommand(int cmd, QVariant& param, int sourceinst)
{
    for (int i = 0; i < kMaxEmuInstances; i++)
    {
        if (i == sourceinst) continue;
        if (!emuInstances[i]) continue;

        emuInstances[i]->handleCommand(cmd, param);
    }
}


void pathInit()
{
    // First, check for the portable directory next to the executable.
    QString appdirpath = QCoreApplication::applicationDirPath();
    QString portablepath = appdirpath + QDir::separator() + "portable";

#if defined(__APPLE__)
    // On Apple platforms we may need to navigate outside an app bundle.
    // The executable directory would be "melonDS.app/Contents/MacOS", so we need to go a total of three steps up.
    QDir bundledir(appdirpath);
    if (bundledir.cd("..") && bundledir.cd("..") && bundledir.dirName().endsWith(".app") && bundledir.cd(".."))
    {
        portablepath = bundledir.absolutePath() + QDir::separator() + "portable";
    }
#endif

    QDir portabledir(portablepath);
    if (portabledir.exists())
    {
        emuDirectory = portabledir.absolutePath();
    }
    else
    {
        // If no overrides are specified, use the default path.
#if defined(__WIN32__) && defined(WIN32_PORTABLE)
        emuDirectory = appdirpath;
#else
        QString confdir;
        QDir config(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation));
        config.mkdir("melonDS");
        confdir = config.absolutePath() + QDir::separator() + "melonDS";
        emuDirectory = confdir;
#endif
    }
}


void setMPInterface(MPInterfaceType type)
{
    // switch to the requested MP interface
    MPInterface::Set(type);

    // set receive timeout
    // TODO: different settings per interface?
    MPInterface::Get().SetRecvTimeout(Config::GetGlobalTable().GetInt("MP.RecvTimeout"));

    // update UI appropriately
    // TODO: decide how to deal with multi-window when it becomes a thing
    for (int i = 0; i < kMaxEmuInstances; i++)
    {
        EmuInstance* inst = emuInstances[i];
        if (!inst) continue;

        MainWindow* win = inst->getMainWindow();
        if (win) win->updateMPInterface(type);
    }
}



MelonApplication::MelonApplication(int& argc, char** argv)
    : QApplication(argc, argv)
{
#if !defined(Q_OS_APPLE)
    setWindowIcon(QIcon(":/melon-icon"));
    #if defined(Q_OS_UNIX)
        setDesktopFileName(QString("net.kuribo64.melonDS"));
    #endif
#endif
}

// TODO: ROM loading should be moved to EmuInstance
// especially so the preloading below and in main() can be done in a nicer fashion

bool MelonApplication::event(QEvent *event)
{
    if (event->type() == QEvent::FileOpen)
    {
        EmuInstance* inst = emuInstances[0];
        MainWindow* win = inst->getMainWindow();
        QFileOpenEvent *openEvent = static_cast<QFileOpenEvent*>(event);

        const QStringList file = win->splitArchivePath(openEvent->file(), true);
        win->preloadROMs(file, {}, true);
    }

    return QApplication::event(event);
}

int main(int argc, char** argv)
{
    sysTimer.start();
    srand(time(nullptr));

    for (int i = 0; i < kMaxEmuInstances; i++)
        emuInstances[i] = nullptr;

    qputenv("QT_SCALE_FACTOR", "1");

#if QT_VERSION_MAJOR == 6 && defined(__WIN32__)
    // Allow using the system dark theme palette on Windows
    qputenv("QT_QPA_PLATFORM", "windows:darkmode=2");
#endif

    printf("melonDS " MELONDS_VERSION "\n");
    printf(MELONDS_URL "\n");

    // easter egg - not worth checking other cases for something so dumb
    if (argc != 0 && (!strcasecmp(argv[0], "derpDS") || !strcasecmp(argv[0], "./derpDS")))
        printf("did you just call me a derp???\n");

    MelonApplication melon(argc, argv);
#ifdef __APPLE__
    // Prevent macOS App Nap / timer coalescing when tabbed out or unfocused
    {
        id procInfo = ((id(*)(Class, SEL))objc_msgSend)(objc_getClass("NSProcessInfo"), sel_registerName("processInfo"));
        id reason = ((id(*)(Class, SEL, const char*))objc_msgSend)(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "melonDS real-time emulation and netplay");
        // NSActivityUserInitiatedAllowingIdleSystemSleep (0x00EFFFFFULL) | NSActivityLatencyCritical (0xFF00000000ULL)
        ((id(*)(id, SEL, unsigned long long, id))objc_msgSend)(
            procInfo, sel_registerName("beginActivityWithOptions:reason:"), 0xFF00EFFFFFULL, reason);
    }
#endif
    pathInit();

    CLI::CommandLineOptions* options = CLI::ManageArgs(melon);

    // http://stackoverflow.com/questions/14543333/joystick-wont-work-using-sdl
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    SDL_SetHint(SDL_HINT_APP_NAME, "melonDS");

    if (SDL_Init(SDL_INIT_HAPTIC) < 0)
    {
        printf("SDL couldn't init rumble\n");
    }
    if (SDL_Init(SDL_INIT_JOYSTICK) < 0)
    {
        printf("SDL couldn't init joystick\n");
    }
    if (SDL_Init(SDL_INIT_SENSOR) < 0)
    {
        printf("SDL couldn't init motion sensors\n");
    }
    if (SDL_Init(SDL_INIT_AUDIO) < 0)
    {
        const char* err = SDL_GetError();
        QString errorStr = "Failed to initialize SDL. This could indicate an issue with your audio driver.\n\nThe error was: ";
        errorStr += err;

        QMessageBox::critical(nullptr, "melonDS", errorStr);
        return 1;
    }

    SDL_JoystickEventState(SDL_ENABLE);

    SDL_InitSubSystem(SDL_INIT_VIDEO);
    SDL_EnableScreenSaver(); SDL_DisableScreenSaver();

    if (!Config::Load())
        QMessageBox::critical(nullptr,
                              "melonDS",
                              "Unable to write to config.\nPlease check the write permissions of the folder you placed melonDS in.");

    camStarted[0] = false;
    camStarted[1] = false;
    camManager[0] = new CameraManager(0, 640, 480, true);
    camManager[1] = new CameraManager(1, 640, 480, true);

    systemThemeName = new QString(QApplication::style()->objectName());

    {
        Config::Table cfg = Config::GetGlobalTable();
        QString uitheme = cfg.GetQString("UITheme");
        if (!uitheme.isEmpty())
        {
            QApplication::setStyle(uitheme);
        }
    }

    // fix for Wayland OpenGL glitches
    QGuiApplication::setAttribute(Qt::AA_NativeWindows, false);
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings, true);

    // default MP interface type is local MP
    // this will be changed if a LAN or netplay session is initiated
    setMPInterface(MPInterface_Local);

#ifdef __APPLE__
    if (!(getenv("MELONDS_NETSYNC_HEADLESS") && *getenv("MELONDS_NETSYNC_HEADLESS")) &&
        QCoreApplication::applicationDirPath().contains("/AppTranslocation/"))
    {
        QString origAppPath;
        if (void* sec = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY))
        {
            using CreateOrigFn = CFURLRef (*)(CFURLRef, CFErrorRef*);
            if (auto fn = (CreateOrigFn)dlsym(sec, "SecTranslocateCreateOriginalPathForURL"))
            {
                QString bundlePath = QDir(QCoreApplication::applicationDirPath() + "/../..").canonicalPath();
                if (CFStringRef cfPath = CFStringCreateWithCString(kCFAllocatorDefault, bundlePath.toUtf8().constData(), kCFStringEncodingUTF8))
                {
                    if (CFURLRef tUrl = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, cfPath, kCFURLPOSIXPathStyle, true))
                    {
                        CFErrorRef cfErr = nullptr;
                        if (CFURLRef oUrl = fn(tUrl, &cfErr))
                        {
                            char buf[4096] = {0};
                            if (CFURLGetFileSystemRepresentation(oUrl, true, (UInt8*)buf, sizeof(buf)))
                                origAppPath = QString::fromUtf8(buf);
                            CFRelease(oUrl);
                        }
                        if (cfErr) CFRelease(cfErr);
                        CFRelease(tUrl);
                    }
                    CFRelease(cfPath);
                }
            }
            dlclose(sec);
        }

        if (!origAppPath.isEmpty() && !origAppPath.contains("/AppTranslocation/"))
        {
            QProcess::execute("/usr/bin/xattr", {"-dr", "com.apple.quarantine", origAppPath});
            if (QProcess::execute("/usr/bin/xattr", {"-p", "com.apple.quarantine", origAppPath}) != 0)
            {
                if (QProcess::startDetached("/usr/bin/open", {"-n", origAppPath}))
                    return 0;
            }
        }

        QMessageBox::warning(nullptr, "melonDS - macOS Quarantine Active",
            "macOS started melonDS.app in Gatekeeper AppTranslocation.\n"
            "This blocks local network multiplayer and external BIOS and ROM folders.\n\n"
            "Fix (run once in Terminal):\n"
            "  xattr -cr \"" + (origAppPath.isEmpty() ? QString("/path/to/melonDS.app") : origAppPath) + "\"\n\n"
            "Also ensure melonDS is allowed under:\n"
            "  System Settings -> Privacy & Security -> Local Network");
    }
#endif

    NetInit();

    NetSync::ApplyCLIOptions(*options);

    if (NetSync::Configured() || (getenv("MELONDS_NETSYNC") && *getenv("MELONDS_NETSYNC")))
    {
        // ---------------- NetSync session ----------------
        QString rompath = options->dsRomPath.has_value() ? *options->dsRomPath : QString();
        std::string err;

        // settings that must be identical on every PC
        {
            Config::Table g = Config::GetGlobalTable();
            QString appDir = QCoreApplication::applicationDirPath();
            auto resolveSidecar = [&](const char* key, const char* filename)
            {
                QStringList candidates = {
                    appDir + QDir::separator() + filename,
                    appDir + "/BIOS and ROM/" + filename,
                    appDir + "/BIOS_and_ROMs/" + filename,
                    appDir + "/../" + filename,
                    appDir + "/../BIOS and ROM/" + filename,
                    appDir + "/../BIOS_and_ROMs/" + filename,
                };
#ifdef __APPLE__
                candidates << (appDir + "/../../../" + filename)
                           << (appDir + "/../../../BIOS and ROM/" + filename)
                           << (appDir + "/../../../BIOS_and_ROMs/" + filename);
#endif
                for (const QString& c : candidates)
                {
                    if (QFile::exists(c))
                    {
                        g.SetString(key, QFileInfo(c).canonicalFilePath().toStdString());
                        return;
                    }
                }
            };
            resolveSidecar("DS.BIOS7Path", "bios7.bin");
            resolveSidecar("DS.BIOS9Path", "bios9.bin");
            resolveSidecar("DS.FirmwarePath", "firmware.bin");
            Config::PreserveGlobalKeys({
                "Emu.DirectBoot", "Emu.ExternalBIOSEnable", "Emu.ConsoleType",
                "Mic.InputType", "MP.RecvTimeout", "MP.AudioMode",
                "Audio.Interpolation", "Audio.BitDepth",
                "3D.Renderer", "3D.Soft.Threaded",
                "AudioSync", "LimitFPS", "PauseLostFocus",
                "JIT.Enable", "JIT.MaxBlockSize", "JIT.LiteralOptimisations",
                "JIT.BranchOptimisations", "JIT.FastMemory"
            });
            g.SetBool("Emu.DirectBoot", true);
            g.SetBool("Emu.ExternalBIOSEnable", true);
            g.SetInt("Emu.ConsoleType", 0);
            g.SetInt("Mic.InputType", 2);
            g.SetInt("MP.RecvTimeout", 10000);
            g.SetInt("MP.AudioMode", 0);
            g.SetInt("Audio.Interpolation", 1);
            g.SetInt("Audio.BitDepth", 2);
            g.SetBool("3D.Soft.Threaded", true);
            g.SetBool("AudioSync", false);
            g.SetBool("LimitFPS", true);
            g.SetBool("PauseLostFocus", false);
        }

        bool netplayOk = !rompath.isEmpty() && NetSync::Start(rompath.toStdString(), err);
        if (!netplayOk)
        {
            if (rompath.isEmpty()) err = "No ROM selected.";
            NetSync::Stop();
            if (err != "Canceled.")
                QMessageBox::warning(nullptr, "Multiplayer", QString::fromStdString(err));
            NetSync::ClearConfigured();
            options->dsRomPath.reset();
        }
        else
        {

        {
            Config::Table g = Config::GetGlobalTable();
            g.SetBool("JIT.Enable", NetSync::UseJIT());
            g.SetInt("JIT.MaxBlockSize", 32);
            g.SetBool("JIT.LiteralOptimisations", true);
            g.SetBool("JIT.BranchOptimisations", true);
        }
        setMPInterface(MPInterface_Deterministic);

        int nplayers = NetSync::NumPlayers();
        int myslot = NetSync::LocalSlot();
        for (int i = 0; i < nplayers; i++)
            createEmuInstance();

        auto findRomByHash = [&](melonDS::u64 targetHash, const QString& expectedName) -> QString
        {
            if (targetHash == 0) return rompath;
            if (NetSync::HashROMFile(rompath.toStdString()) == targetHash) return rompath;

            QStringList dirs;
            dirs << QFileInfo(rompath).absolutePath();
            {
                Config::Table g = Config::GetGlobalTable();
                Config::Array recent = g.GetArray("RecentROM");
                for (int r = 0; r < (int)recent.Size(); r++)
                {
                    QString rp = QString::fromStdString(recent.GetString(r));
                    if (!rp.isEmpty()) dirs << QFileInfo(rp).absolutePath();
                }
                QString lastFolder = g.GetQString("LastROMFolder");
                if (!lastFolder.isEmpty()) dirs << lastFolder;
            }
            QStringList uniqueDirs;
            for (const QString& d : dirs)
            {
                QString c = QFileInfo(d).canonicalFilePath();
                if (!c.isEmpty() && !uniqueDirs.contains(c, Qt::CaseInsensitive)) uniqueDirs << c;
            }

            QSet<QString> hashed;
            for (int pass = 0; pass < 2; pass++)
            {
                for (const QString& d : uniqueDirs)
                {
                    QDir dir(d);
                    const QFileInfoList entries = dir.entryInfoList(QStringList() << "*.nds" << "*.NDS", QDir::Files);
                    for (const QFileInfo& fi : entries)
                    {
                        QString p = fi.canonicalFilePath();
                        if (pass == 0 && fi.fileName().compare(expectedName, Qt::CaseInsensitive) != 0) continue;
                        if (hashed.contains(p.toLower())) continue;
                        hashed.insert(p.toLower());
                        if (NetSync::HashROMFile(p.toStdString()) == targetHash)
                            return p;
                    }
                }
            }
            return {};
        };

        for (int i = 0; i < nplayers; i++)
        {
            EmuInstance* inst = emuInstances[i];
            QString e;
            bool ok;
            if (i == 0 || NetSync::MultiCard())
            {
                QString slotRom = rompath;
                if (NetSync::MultiCard() && i != myslot)
                {
                    melonDS::u64 targetHash = NetSync::PlayerRomHash(i);
                    if (targetHash != 0 && targetHash != NetSync::PlayerRomHash(myslot))
                    {
                        slotRom = findRomByHash(targetHash, QString::fromStdString(NetSync::PlayerRomName(i)));
                        if (slotRom.isEmpty())
                        {
                            QString expectedName = QString::fromStdString(NetSync::PlayerRomName(i));
                            if (expectedName.isEmpty()) expectedName = "matching .nds ROM";
                            QMessageBox::critical(nullptr, "Multiplayer",
                                QString("Missing ROM for %1 (%2).\n\nPut that .nds file in the same folder as your own ROM to play with different game versions.")
                                    .arg(QString::fromStdString(NetSync::PlayerName(i)), expectedName));
                            NetSync::Stop();
                            deleteAllEmuInstances();
                            SDL_Quit();
                            return 1;
                        }
                    }
                }
                NetSync::Log("boot instance %d (%s, %s): %s\n", i, i == myslot ? "this PC" : "other player",
                    NetSync::PlayerName(i).c_str(), QFileInfo(slotRom).fileName().toStdString().c_str());
                ok = inst->getEmuThread()->bootROM(QStringList{slotRom}, e);
            }
            else
            {
                NetSync::Log("boot instance %d (%s, %s): firmware (Download Play)\n", i, i == myslot ? "this PC" : "other player",
                    NetSync::PlayerName(i).c_str());
                ok = inst->getEmuThread()->bootFirmware(e);
            }

            if (!ok)
            {
                QMessageBox::critical(nullptr, "Multiplayer", QString("Failed to start instance %1: %2").arg(i + 1).arg(e));
                NetSync::Stop();
                deleteAllEmuInstances();
                SDL_Quit();
                return 1;
            }
        }

        // every PC starts each DS instance with that slot's synced save data
        for (int i = 0; i < nplayers; i++)
        {
            const auto& sav = NetSync::PlayerSave(i);
            if (!sav.empty() && emuInstances[i]->getNDS())
                emuInstances[i]->getNDS()->SetNDSSave(sav.data(), (u32)sav.size());
        }

        // only show the DS this PC controls; hidden instances skip pixel rasterization and host audio resampling
        for (int i = 0; i < nplayers; i++)
        {
            if (NDS* nds = emuInstances[i]->getNDS())
            {
                nds->GPU.SetSkipRender(i != myslot);
                nds->SPU.SetSkipOutput(i != myslot);
            }

            MainWindow* w = emuInstances[i]->getMainWindow();
            if (w) w->hide();
        }

        if (!NetSync::WaitAndGo(err))
        {
            NetSync::FinishLoading();
            QMessageBox::critical(nullptr, "Multiplayer", QString::fromStdString(err));
            NetSync::Stop();
            deleteAllEmuInstances();
            SDL_Quit();
            return 1;
        }

        NetSync::FinishLoading();
        if (!getenv("MELONDS_NETSYNC_HEADLESS") && emuInstances[myslot])
        {
            if (MainWindow* w = emuInstances[myslot]->getMainWindow())
            {
                for (int wi = 0; wi < kMaxWindows; wi++)
                {
                    MainWindow* ew = emuInstances[myslot]->getWindow(wi);
                    if (ew && ew != w) ew->show();
                }
                w->show();
                w->raise();
                w->activateWindow();
                NetSync::ShowChatWindow();
            }
        }

        int ret = melon.exec();
        NetSync::Abort();
        NetSync::ArmExitWatchdog();
        if (emuInstances[myslot])
        {
            emuInstances[myslot]->getEmuThread()->emuExit();
            emuInstances[myslot]->getEmuThread()->wait();
        }
        NetSync::Stop();
        delete options;
        deleteAllEmuInstances();
        delete camManager[0];
        delete camManager[1];
        SDL_Quit();
        return ret;
        }
    }

    createEmuInstance();

    {
        MainWindow* win = emuInstances[0]->getMainWindow();
        bool memberSyntaxUsed = false;
        const auto prepareRomPath = [&](const std::optional<QString> &romPath,
                                        const std::optional<QString> &romArchivePath) -> QStringList
        {
            if (!romPath.has_value())
                return {};

            if (romArchivePath.has_value())
                return {*romPath, *romArchivePath};

            const QStringList path = win->splitArchivePath(*romPath, true);
            if (path.size() > 1) memberSyntaxUsed = true;
            return path;
        };

        const QStringList dsfile = prepareRomPath(options->dsRomPath, options->dsRomArchivePath);
        const QStringList gbafile = prepareRomPath(options->gbaRomPath, options->gbaRomArchivePath);

        if (memberSyntaxUsed) printf("Warning: use the a.zip|b.nds format at your own risk!\n");

        win->preloadROMs(dsfile, gbafile, options->boot);

        if (options->fullscreen)
            win->toggleFullscreen();

        if (const char* od = getenv("MELONDS_OPEN_DIALOG"))
        {
            if (strcmp(od, "host") == 0)
                QTimer::singleShot(350, win, [win]() { QMetaObject::invokeMethod(win, "onNPStartHost"); });
            else if (strcmp(od, "join") == 0)
                QTimer::singleShot(350, win, [win]() { QMetaObject::invokeMethod(win, "onNPStartClient"); });
        }
    }

    int ret = melon.exec();

    delete options;

    // if we get here, all the existing emu instances should have been deleted already
    // but with this we make extra sure they are all deleted
    deleteAllEmuInstances();

    delete camManager[0];
    delete camManager[1];

    Config::Save();

    SDL_Quit();
    return ret;
}
