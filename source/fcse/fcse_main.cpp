// Entry point for the FCSE build, in place of dllmain.cpp's ASI one.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <fcse_api.h>

// Importing a feature module is what pulls its registration in. The list is dllmain.cpp's minus the
// modules premake5-fcse.lua leaves out, written by tools/fcse/generate.py: do not edit it by hand.
import common;
import dunia;
import settings;
import logging;

// <generated:imports>
import common;
import dunia;
import settings;
import skipintro;
import titlescreen;
import fov;
import jackaltapes;
import bonuscontent;
import menucursor;
import mousespeed;
import inputdevice;
import looksensitivity;
import inputtoggles;
import turretexitbind;
import custombinds;
import keylabels;
import vibration;
import gamepads;
import controllerprompts;
import loadingscreen;
import systemdetection;
import maxfps;
import aniso;
import renderconfig;
import shadowresolution;
import shadowfilter;
import rimlighting;
import postfx;
import saturation;
import smaa;
import consolegamma;
import volumetrics;
import volumetricclouds;
import borderless;
import internalres;
import affinity;
import utilisation;
import focuspause;
import limitedsaving;
import saveonmissioncomplete;
import blinkingitems;
import hitindicator;
import hudfadeout;
import tutorialmessages;
import glider;
import truck;
import dlcvehiclecolors;
import entitylibrary;
import glassdecals;
import grassdepthpass;
import fpsfixes;
import guiduplicates;
import hudfixes;
import debug;
import framecapture;
import logging;
import crashdump;
import effectsorting;
// </generated:imports>

extern "C"
{
    bool __declspec(dllexport) FCSE_Load(const FCSE_PluginAPI* pApi)
    {
        if (pApi == nullptr)
            return false;

        if (pApi->apiVersion != FCSE_API_VERSION)
        {
            pApi->Log("FC2JackalFix was built against a different FCSE plugin API, not loading");
            return false;
        }

        if (!FCSE::Bind(pApi))
        {
            pApi->Log("FC2JackalFix could not bind the FCSE address library, not loading");
            return false;
        }

        if (pApi->duniaModule == nullptr)
        {
            pApi->Log("FC2JackalFix was handed no Dunia.dll, not loading");
            return false;
        }

        // Before the events: every Bind applies its setting as it subscribes, so the values have to
        // be in hand first.
        RegisterJackalFixSettings();

        // dllmain.cpp's Init then its Dunia.dll callback: FCSE loads plugins once Dunia.dll is mapped
        // and before any engine code runs, which is both moments the ASI build waits for.
        JackalFix::onStartupPromptEvent().executeAll();
        JackalFix::onInitEvent().executeAll();
        InitDunia();

        pApi->Log("FC2JackalFix loaded");
        return true;
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved)
{
    if (reason == DLL_PROCESS_DETACH)
    {
        JackalFix::onShutdownEvent().executeAll();
    }
    return TRUE;
}
