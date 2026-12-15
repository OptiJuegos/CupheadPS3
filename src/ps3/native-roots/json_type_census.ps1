param([Parameter(Mandatory=$true)][string]$IlDirectory,
      [Parameter(Mandatory=$true)][string]$CecilPath,
      [Parameter(Mandatory=$true)][string]$Output)
$ErrorActionPreference = 'Stop'
Add-Type -Path (Resolve-Path $CecilPath)
function Types($types) {
    foreach ($t in $types) { $t; Types $t.NestedTypes }
}
function ScopeName($type) {
    if ($type -is [Mono.Cecil.TypeDefinition]) { return $type.Module.Assembly.Name.Name }
    if ($type.Scope -is [Mono.Cecil.AssemblyNameReference]) { return $type.Scope.Name }
    if ($type.Scope -is [Mono.Cecil.ModuleDefinition]) { return $type.Scope.Assembly.Name.Name }
    throw ('Unsupported metadata scope: ' + $type.FullName)
}
$evidence = [System.Collections.Generic.List[object]]::new()
$unresolved = [System.Collections.Generic.List[object]]::new()
$assemblies = @(Get-ChildItem -LiteralPath $IlDirectory -Filter '*.dll' | Sort-Object Name)
foreach ($file in $assemblies) {
    $a = [Mono.Cecil.AssemblyDefinition]::ReadAssembly($file.FullName)
    try {
        foreach ($t in (Types $a.MainModule.Types)) {
            foreach ($m in $t.Methods) {
                if (-not $m.HasBody) { continue }
                $ins = $m.Body.Instructions
                for ($i=0; $i -lt $ins.Count; $i++) {
                    $call = $ins[$i]; $target = $call.Operand
                    if ($call.OpCode.Code.ToString() -notin @('Call','Callvirt') -or $target -isnot [Mono.Cecil.MethodReference] -or $target.DeclaringType.FullName -ne 'UnityEngine.JsonUtility') { continue }
                    $site = @{caller_assembly=$a.Name.Name; caller=$m.FullName; offset=$call.Offset; target=$target.FullName}
                    $type = $null
                    # Exact generic FromJson<T>, or an adjacent concrete typeof argument.
                    if ($target.Name -eq 'FromJson' -and $target -is [Mono.Cecil.GenericInstanceMethod] -and $target.GenericArguments.Count -eq 1) {
                        $type = $target.GenericArguments[0]
                    } elseif ($target.Name -eq 'FromJson' -and $i -ge 2 -and $ins[$i-2].OpCode.Code.ToString() -eq 'Ldtoken' -and $ins[$i-2].Operand -is [Mono.Cecil.TypeReference] -and $ins[$i-1].OpCode.Code.ToString() -eq 'Call' -and $ins[$i-1].Operand.FullName -eq 'System.Type System.Type::GetTypeFromHandle(System.RuntimeTypeHandle)') {
                        $type = $ins[$i-2].Operand
                    }
                    # Do not infer a concrete dynamic type merely from an object argument.
                    if ($null -ne $type -and $type -isnot [Mono.Cecil.TypeSpecification] -and $type -isnot [Mono.Cecil.GenericParameter] -and -not $type.ContainsGenericParameter -and -not $type.HasGenericParameters) {
                        $site['type']=$type.FullName; $site['assembly']=ScopeName $type; $evidence.Add($site)
                    } else {
                        $site['reason']='no exact closed type argument; requires independent data-flow evidence'; $unresolved.Add($site)
                    }
                }
            }
        }
    } finally { $a.Dispose() }
}
$result = @{evidence=@($evidence.ToArray()); unresolved=@($unresolved.ToArray()); inputs=@($assemblies | Get-FileHash -Algorithm SHA256 | Select-Object Path,Hash)}
$stream=[IO.File]::Open($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output),[IO.FileMode]::CreateNew)
try { $writer=[IO.StreamWriter]::new($stream,[Text.UTF8Encoding]::new($false)); $writer.Write(($result | ConvertTo-Json -Depth 8)); $writer.Dispose() } finally { $stream.Dispose() }
Write-Output ('concrete={0} unresolved={1}' -f $evidence.Count,$unresolved.Count)
