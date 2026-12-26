-- Freecam: LeviLauncher native mod (Android arm64).
-- Works with the files in src/ and scripts/ (as in the zip) or with everything in the repo root
-- (flat upload from a phone). The build stops with an error if main.cpp cannot be found.
-- One "cannot match add_files" warning in the log is normal: it is the layout that is not used.
--
-- Build: xmake f -y -p android -a arm64-v8a -m release --ndk=/path/to/android-ndk-r28c && xmake -y
-- Output: build/android/arm64-v8a/release/libFreecam.so and Freecam.levipack

add_rules("mode.debug", "mode.release")
set_policy("package.requires_lock", true)

package("preloader")
    set_homepage("https://github.com/LiteLDev/preloader-android")
    set_description("Preloader Android")
    add_urls("https://github.com/LiteLDev/preloader-android.git")
    add_versions("main", "main")
    add_deps("cmake")
    on_install("android", function (package)
        import("package.tools.cmake").install(package)
    end)
package_end()

add_requires("preloader")
add_requires("nlohmann_json v3.11.3")
-- pl/Logger.hpp includes <fmt/format.h>. glm and entt are listed because the BedrockTools build
-- (same preloader) has them and other pl headers may pull them in; they are header-only and harmless.
add_requires("fmt", "glm", "entt")

target("Freecam")
    set_kind("shared")
    set_languages("c++20")
    set_strip("all")
    add_files("src/*.cpp")
    add_files("*.cpp")
    add_includedirs("src")
    add_includedirs(".")
    add_packages("preloader", "nlohmann_json", "fmt", "glm", "entt")

    if is_plat("android") then
        add_cxflags("-fPIC", "-fno-rtti", {force = true})
        add_links("android", "log", "GLESv3", "EGL")
    end

    -- Stop early instead of producing an empty library when main.cpp is not in the repo.
    on_load(function (target)
        local found = os.isfile(path.join(os.projectdir(), "src", "main.cpp"))
            or os.isfile(path.join(os.projectdir(), "main.cpp"))
        assert(found, "main.cpp not found: put it in src/ or in the repo root")
    end)

    -- Package libFreecam.so + manifest.json into Freecam.levipack next to the library.
    after_build(function (target)
        if not target:is_plat("android") then
            return
        end
        import("lib.detect.find_tool")
        local script = path.join(os.projectdir(), "scripts", "package_levipack.py")
        if not os.isfile(script) then
            script = path.join(os.projectdir(), "package_levipack.py")
        end
        assert(os.isfile(script), "package_levipack.py not found: put it in scripts/ or in the repo root")
        local python = find_tool("python3") or find_tool("python")
        local args = {}
        if not python then
            python = find_tool("py")
            args = {"-3"}
        end
        assert(python, "Python 3 is required to package the .levipack")
        table.insert(args, script)
        table.insert(args, "--library")
        table.insert(args, target:targetfile())
        table.insert(args, "--output")
        table.insert(args, path.join(target:targetdir(), "Freecam.levipack"))
        os.vrunv(python.program, args)
    end)
