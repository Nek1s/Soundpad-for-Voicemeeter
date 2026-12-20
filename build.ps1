param([string]$Compiler)

$ErrorActionPreference = 'Stop'
if (-not $Compiler) {
    $compilerCommand = Get-Command x86_64-w64-mingw32-clang++ -ErrorAction SilentlyContinue
    if (-not $compilerCommand) {
        $compilerCommand = Get-Command zig -ErrorAction SilentlyContinue
    }
    if (-not $compilerCommand) {
        throw 'Add LLVM-MinGW or Zig to PATH, or specify the compiler with -Compiler.'
    }
    $Compiler = $compilerCommand.Source
}

$sources = Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'src') -Filter '*.cpp'
$output = Join-Path $PSScriptRoot 'VM Soundpad.exe'
$compilerOptions = @('-mwindows', '-D_WIN32_WINNT=0x0a00')
if ([IO.Path]::GetFileNameWithoutExtension($Compiler) -eq 'zig') {
    $compilerOptions = @('c++', '-target', 'x86_64-windows-gnu', '-Wl,--subsystem,windows')
}
& $Compiler @compilerOptions '-std=c++20' '-Os' '-flto' '-static' '-s' '-pipe' '-Wall' '-Wextra' '-Wpedantic' `
    '-municode' '-DUNICODE' '-D_UNICODE' '-DNOMINMAX' `
    $sources.FullName '-lole32' '-luuid' '-lshell32' '-ladvapi32' '-lgdi32' '-lcomctl32' '-lmfuuid' '-o' $output
if ($LASTEXITCODE -ne 0) {
    throw "Compilation failed ($LASTEXITCODE)."
}
Get-Item -LiteralPath $output | Select-Object FullName, Length
