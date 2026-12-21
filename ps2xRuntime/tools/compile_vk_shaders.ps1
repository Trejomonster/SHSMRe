param(
    [Parameter(Mandatory=$true)][string]$VulkanSdkDir
)

$ErrorActionPreference = "Stop"
$glslc = Join-Path $VulkanSdkDir "Bin\glslc.exe"
if (-not (Test-Path $glslc)) {
    throw "glslc.exe not found at $glslc"
}

$shaderDir = "C:\Users\Eduardo\.gemini\antigravity\scratch\ps2recomp_vulkan\ps2xRuntime\src\lib\gs\shaders"
$outHeader = "C:\Users\Eduardo\.gemini\antigravity\scratch\ps2recomp_vulkan\ps2xRuntime\src\lib\gs\vk_shaders_spv.h"

$shaders = @(
    @{ File = "main.vert";           Sym = "kSpvMainVert";         Env = "vulkan1.1" },
    @{ File = "main.frag";           Sym = "kSpvMainFrag";         Env = "vulkan1.1" },
    @{ File = "g_to_a.frag";         Sym = "kSpvGtoAFrag";         Env = "vulkan1.1" },
    @{ File = "clut_l2l.frag";       Sym = "kSpvClutL2lFrag";      Env = "vulkan1.1" },
    @{ File = "present_cas.vert";    Sym = "kSpvPresentCasVert";   Env = "vulkan1.1" },
    @{ File = "present_cas.frag";    Sym = "kSpvPresentCasFrag";    Env = "vulkan1.1" }
)

$sb = [System.Text.StringBuilder]::new()
[void]$sb.AppendLine("#pragma once")
[void]$sb.AppendLine("#include <cstdint>")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("namespace ps2_vk")
[void]$sb.AppendLine("{")

foreach ($s in $shaders) {
    $src = Join-Path $shaderDir $s.File
    $spv = Join-Path $shaderDir ($s.File + ".spv")
    $envArg = "--target-env=$($s.Env)"
    & $glslc $envArg "-O" $src "-o" $spv
    if ($LASTEXITCODE -ne 0) {
        throw "Failed compiling $($s.File)"
    }
    $bytes = [System.IO.File]::ReadAllBytes($spv)
    if (($bytes.Length % 4) -ne 0) {
        throw "SPIR-V size not multiple of 4 for $($s.File)"
    }
    $count = $bytes.Length / 4
    [void]$sb.AppendLine("    static constexpr uint32_t $($s.Sym)[$count] = {")
    $line = "        "
    for ($i = 0; $i -lt $count; $i++) {
        $word = [System.BitConverter]::ToUInt32($bytes, $i * 4)
        $line += ("0x{0:X8}u" -f $word)
        if ($i + 1 -lt $count) { $line += ", " }
        if ((($i + 1) % 8) -eq 0 -or ($i + 1) -eq $count) {
            [void]$sb.AppendLine($line)
            $line = "        "
        }
    }
    [void]$sb.AppendLine("    };")
    [void]$sb.AppendLine("")
}

[void]$sb.AppendLine("} // namespace ps2_vk")
[System.IO.File]::WriteAllText($outHeader, $sb.ToString(), [System.Text.UTF8Encoding]::new($false))
Write-Output "Generated $outHeader successfully"
