# Builds the plugin and nam_render.exe with the Visual Studio 2022 Build Tools.
#   .\build.ps1 -Juce <folder> -Nam <folder> -Eigen <folder> [-Build C:\tmbuild] [-Target ToneMatch_VST3]
# Keep the build folder path short: Windows limits how long file names can get.
param(
    [Parameter(Mandatory)] [string] $Juce,
    [Parameter(Mandatory)] [string] $Nam,
    [Parameter(Mandatory)] [string] $Eigen,
    [string] $Build = "C:\tmbuild",
    [string[]] $Target = @("nam_render", "ToneMatch_VST3", "tone_match_tests"),
    [int] $Jobs = 6
)
$vs = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools"
$cmake = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$ninja = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

# Take over the compiler's environment variables
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2] }
}

if (-not (Test-Path "$Build\build.ninja")) {
    & $cmake -S $PSScriptRoot -B $Build -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" -DCMAKE_BUILD_TYPE=Release `
        "-DJUCE_DIR=$($Juce -replace '\\','/')" "-DNAM_DIR=$($Nam -replace '\\','/')" "-DEIGEN_DIR=$($Eigen -replace '\\','/')"
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
& $cmake --build $Build --target $Target --parallel $Jobs
exit $LASTEXITCODE
