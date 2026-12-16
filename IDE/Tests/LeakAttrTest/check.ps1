param([string]$BeefBuild, [string]$Platform = "")

$buildArgs = @("-clean", "-proddir=$PSScriptRoot", "-test")
if ($Platform -ne "") { $buildArgs += "-platform=$Platform" }
$log = & $BeefBuild @buildArgs 2>&1 | ForEach-Object { "$_" }
$exitCode = $LASTEXITCODE

$test = ""
$verdicts = @()
foreach ($line in $log)
{
	if ($line -match "^Testing '([^']*)'") { $test = $Matches[1] }
	if ($line -match "^ERROR: Test failed\.") { $verdicts += "failed $test" }
	if (($line -match "^Failed test ") -or ($line -match "exited with error code")) { $verdicts += "died: $line" }
}

$want = "failed LeakAttrTest.Tests.A_Leaks|failed LeakAttrTest.Tests.D_LeaksTwo"
if (($exitCode -eq 0) -or (($verdicts -join "|") -ne $want) -or (-not ($log -contains "ERROR: Failed 2 tests")))
{
	$log | Write-Output
	exit 1
}
exit 0
