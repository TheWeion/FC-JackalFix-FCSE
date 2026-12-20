-- The FCSE build, layered over upstream's premake5.lua without editing it, so upstream merges never
-- conflict here. Generates both projects: ./premake5 vs2026 --file=premake5-fcse.lua
--
-- FC2JackalFix       the stock .asi, as upstream builds it
-- FC2JackalFix-FCSE  the same fixes as an FCSE plugin, bin\fcse\FC2JackalFix.dll for bin\plugins\
dofile("premake5.lua")

filter {}

local gamedir = os.getenv("FC2DIR") or "C:/Program Files (x86)/Steam/steamapps/common/Far Cry 2/"

project "FC2JackalFix"
   -- The FCSE entry point and settings module declare what this project already has.
   removefiles { "source/fcse/**" }

-- Everything under source/ is shared; what differs is the entry point, where settings live, and that
-- hooking and patching go through the loader. See .github/README.md.
project "FC2JackalFix-FCSE"
   targetname "FC2JackalFix"
   targetextension ".dll"
   defines { "FCSE_BUILD" }

   -- The shims stand in for injector, safetyhook and IniReader under the names common.hxx includes,
   -- so no feature module changes to reach FCSE instead.
   removeincludedirs {
      "external/injector/include",
      "external/injector/safetyhook/include",
      "external/injector/zydis",
      "external/inireader",
   }
   includedirs { "source/fcse/shim", "external/fcse" }

   removefiles {
      "external/injector/**",
      "data/bin/plugins/*.ini",
      "source/dllmain.cpp",       -- fcse_main.cpp is the entry point here
      "source/core/settings.ixx", -- source/fcse/settings.ixx registers with FCSE instead
      -- tools/fcse/generate.py reads this block: these modules are also left out of fcse_main.cpp.
      -- <fcse-removed>
      "source/core/updatecheck.ixx",         -- it offers the ASI release, which is not what is installed
      "source/system/largeaddressaware.ixx", -- FCSE.exe is linked large address aware already
      "source/ui/jackalfixmenu.ixx",         -- FCSE's Mod Configuration Menu carries the rows
      "source/ui/settingspanel.ixx",         -- the F10 overlay drives jackalfixmenu's rows
      -- </fcse-removed>
   }

   setpaths(gamedir, "bin/FCSE.exe", "bin/plugins/")
   -- After setpaths, which points every project at bin\: the two share a target name.
   targetdir "bin/fcse"
