param(
    [Parameter(Mandatory=$true)][string[]]$Census,
    [Parameter(Mandatory=$true)][string]$IlDirectory,
    [Parameter(Mandatory=$true)][string]$Cecil,
    [Parameter(Mandatory=$true)][string]$Output
)
$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $Output) { throw "Refusing to replace $Output" }
Add-Type -Path (Resolve-Path -LiteralPath $Cecil).Path
$catalog = @{}
foreach ($dll in Get-ChildItem -LiteralPath $IlDirectory -Filter '*.dll' -File) {
    $asm = [Mono.Cecil.AssemblyDefinition]::ReadAssembly($dll.FullName)
    try {
        $name = $asm.Name.Name
        if ($catalog.ContainsKey($name)) { throw "Duplicate IL assembly $name" }
        $types = @{}
        $queue = New-Object 'System.Collections.Generic.Queue[Mono.Cecil.TypeDefinition]'
        foreach ($t in $asm.MainModule.Types) { $queue.Enqueue($t) }
        while ($queue.Count) {
            $t = $queue.Dequeue()
            $types[$t.FullName.Replace('/','+')] = $true
            foreach ($nested in $t.NestedTypes) { $queue.Enqueue($nested) }
        }
        $catalog[$name] = $types
    } finally { $asm.Dispose() }
}
$roots = @{}
$aliases = @{ AudioMixerController='AudioMixer'; AudioMixerGroupController='AudioMixerGroup'; AudioMixerSnapshotController='AudioMixerSnapshot'; AnimatorController='RuntimeAnimatorController' }
function Add-Root([string]$Assembly,[string]$Type,[string]$Kind) {
    if (-not $catalog.ContainsKey($Assembly) -or -not $catalog[$Assembly].ContainsKey($Type)) { throw "Missing definition: $Assembly / $Type" }
    $key = "$Assembly`t$Type"
    if (-not $roots.ContainsKey($key) -or $Kind -eq 'members') { $roots[$key] = $Kind }
}
foreach ($path in $Census) {
    $data = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
    foreach ($script in $data.scripts) { Add-Root $script.assembly $script.name 'members' }
    foreach ($class in $data.classes.PSObject.Properties.Name) {
        if ($class -eq 'MonoBehaviour') { continue }
        $name = if ($aliases.ContainsKey($class)) { $aliases[$class] } else { $class }
        $matches = @(foreach ($assembly in $catalog.Keys) {
            if (-not $assembly.StartsWith('UnityEngine',[StringComparison]::Ordinal)) { continue }
            foreach ($ns in @('UnityEngine','UnityEngine.Audio','UnityEngine.U2D')) {
                $type = "$ns.$name"
                if ($catalog[$assembly].ContainsKey($type)) { [pscustomobject]@{Assembly=$assembly; Type=$type} }
            }
        })
        if ($matches.Count -ne 1) { throw "Expected exactly one definition for Unity class $class, found $($matches.Count)" }
        Add-Root $matches[0].Assembly $matches[0].Type 'allocation'
    }
}
$lines = @('# Explicit CHOB pointer census; opaque serialized bytes and dynamic loads are not included.') + @(foreach ($key in ($roots.Keys | Sort-Object)) { "$key`t$($roots[$key])" })
[System.IO.File]::WriteAllLines([System.IO.Path]::GetFullPath($Output), [string[]]$lines, (New-Object System.Text.UTF8Encoding($false)))
Write-Output "$($roots.Count) verified type definitions in $Output"
