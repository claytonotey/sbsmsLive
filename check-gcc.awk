# Read the verbose output of a fresh Arch GCC Release build. Use -v cli=1 for a CLI-only build.
function fail(reason) {
    print "FAIL: " reason > "/dev/stderr"
    failed = 1
}
{
    compile = output = input = optimize = standard = arch = assertions = thread = sdl = ""
    for (i = 1; i <= NF; ++i) {
        arg = $i
        if (arg == "-c") compile = 1
        if (arg == "-o") { output = $(i+1); gsub(/["']/, "", output) }
        if (arg ~ /(^|\/)(main|player)\.cpp["']?$/) {
            input = arg
            sub(/^.*\//, "", input)
            gsub(/["']/, "", input)
        }
        if (arg ~ /^-O([0-9]+|g|s|z|fast)?$/) optimize = arg
        if (arg ~ /^-std=/) standard = arg
        if (arg ~ /^-march=/) arch = arg
        if (arg ~ /^-DNDEBUG(=.*)?$/) assertions = 1
        if (arg == "-UNDEBUG") assertions = ""
        if (arg == "-pthread") thread = 1
        if (arg ~ /^-DSBSMS_SDL(=.*)?$/) sdl = 1
        if (arg == "-USBSMS_SDL") sdl = ""
    }
    if (compile && input) {
        print $0
        compiled[input] = 1
        if (standard != "-std=c++17" || optimize != "-O3" || arch != "-march=native" || !assertions || !thread)
            fail(input " needs -std=c++17 -O3 -DNDEBUG -march=native -pthread")
        if ((!cli && !sdl) || (cli && sdl)) fail(input " SDL definition differs from the requested build")
    } else if (!compile && output ~ /(^|\/)sbsms$/) {
        print $0
        linked = 1
        if (!thread) fail("executable link needs -pthread")
        if (!cli && $0 !~ /(^|[[:space:]\/"])(-lSDL2|(-l:)?libSDL2)($|[-.:[:space:]"])/) fail("missing SDL2 library on link line")
    }
}
END {
    if (!compiled["main.cpp"] || (!cli && !compiled["player.cpp"]) || !linked)
        fail("missing commands: use the verbose log from a fresh Make or Ninja build")
    if (!failed) print "PASS: native GCC Release compile and link flags"
    exit failed ? 1 : 0
}
