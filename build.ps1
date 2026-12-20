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

$sourceDirectory = Join-Path $PSScriptRoot 'src'
$sources = Get-ChildItem -LiteralPath $sourceDirectory -Filter '*.cpp'
$output = Join-Path $PSScriptRoot 'VM Soundpad.exe'
$Compiler = (Get-Command $Compiler -CommandType Application).Source
$isZig = [IO.Path]::GetFileNameWithoutExtension($Compiler) -eq 'zig'
$compilerOptions = @('-mwindows', '-D_WIN32_WINNT=0x0a00')
if ($isZig) {
    $compilerOptions = @('c++', '-target', 'x86_64-windows-gnu', '-Wl,--subsystem,windows')
}

$resource = Join-Path ([IO.Path]::GetTempPath()) "vm-soundpad-$([guid]::NewGuid()).res"
try {
    Push-Location -LiteralPath $sourceDirectory
    try {
        if ($isZig) {
            & $Compiler 'rc' '/fo' $resource 'soundpad.rc'
        } else {
            $windres = Join-Path (Split-Path -Parent $Compiler) 'x86_64-w64-mingw32-windres.exe'
            & $windres '-i' 'soundpad.rc' '-O' 'res' '-o' $resource
        }
        if ($LASTEXITCODE -ne 0) { throw "Resource compilation failed ($LASTEXITCODE)." }
    } finally {
        Pop-Location
    }
    & $Compiler @compilerOptions '-std=c++20' '-Os' '-flto' '-static' '-s' '-pipe' '-Wall' '-Wextra' '-Wpedantic' `
        '-municode' '-DUNICODE' '-D_UNICODE' '-DNOMINMAX' `
        $sources.FullName $resource '-lole32' '-luuid' '-lshell32' '-ladvapi32' '-lgdi32' '-lcomctl32' '-lmfuuid' '-o' $output
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed ($LASTEXITCODE)." }
} finally {
    if (Test-Path -LiteralPath $resource) { Remove-Item -LiteralPath $resource }
}
Get-Item -LiteralPath $output | Select-Object FullName, Length
