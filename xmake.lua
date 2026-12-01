-- Freecam: LeviLauncher native mod (Android arm64).
-- Build: xmake f -y -p android -a arm64-v8a -m release --ndk=/path/to/android-ndk-r28c && xmake -y
-- Output: build/android/arm64-v8a/release/libFreecam.so and Freecam.levipack
--
-- The package recipe for "preloader" (it provides the pl/*.hpp headers) follows the one used by
-- BedrockTools. If your F5 Camera Noclip project has a working xmake.lua, its preloader / nlohmann_json
-- lines are the ones to trust: copy them over these.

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

target("Freecam")
    set_kind("shared")
    set_languages("c++20")
    set_strip("all")
    add_files("src/*.cpp")
    add_includedirs("src")
    add_packages("preloader", "nlohmann_json")

    if is_plat("android") then
        add_cxflags("-fPIC", "-fno-rtti", {force = true})
        add_links("android", "log")
    end

    -- Package libFreecam.so + manifest.json into Freecam.levipack next to the library.
    after_build(function (target)
        if not target:is_plat("android") then
            return
        end
        import("lib.detect.find_tool")
        local python = find_tool("python3") or find_tool("python")
        local args = {}
        if not python then
            python = find_tool("py")
            args = {"-3"}
        end
        assert(python, "Python 3 is required to package the .levipack")
        table.insert(args, path.join(os.projectdir(), "scripts", "package_levipack.py"))
        table.insert(args, "--library")
        table.insert(args, target:targetfile())
        table.insert(args, "--output")
        table.insert(args, path.join(target:targetdir(), "Freecam.levipack"))
        os.vrunv(python.program, args)
    end)
