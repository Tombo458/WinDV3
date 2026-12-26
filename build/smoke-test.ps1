<#
.SYNOPSIS
    Starts a packaged WinDV and checks what can be checked without a camcorder.

.DESCRIPTION
    Extracts the portable zip, starts WinDV.exe, waits for its window and presses
    Browse, which must open the folder dialog.

.EXAMPLE
    build\smoke-test.ps1 -Zip dist\WinDV-3.0.0-x64-portable.zip
#>
param([Parameter(Mandatory)] [string] $Zip)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$auto = [System.Windows.Automation.AutomationElement]
$scope = [System.Windows.Automation.TreeScope]
$everything = [System.Windows.Automation.Condition]::TrueCondition

function Wait-Until([scriptblock] $Test, [int] $Seconds) {
    $end = (Get-Date).AddSeconds($Seconds)
    do {
        $found = & $Test
        if ($found) { return $found }
        Start-Sleep -Milliseconds 500
    } while ((Get-Date) -lt $end)
}

function Find-Named($Parent, [string] $Name) {
    $byName = [System.Windows.Automation.PropertyCondition]::new($auto::NameProperty, $Name)
    $Parent.FindFirst($scope::Descendants, $byName)
}

function Invoke-Button($Button) {
    $Button.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
}

function Get-Texts($Parent) {
    $Parent.FindAll($scope::Descendants, $everything) | ForEach-Object { $_.Current.Name } | Where-Object { $_ }
}

# The folder dialog belongs to WinDV or to Windows' PickerHost, so look everywhere.
function Get-Dialogs {
    @($auto::RootElement.FindAll($scope::Children, $everything)) + @($window.FindAll($scope::Children, $everything)) |
        Where-Object { $_.Current.ClassName -eq '#32770' }
}

$folder = Join-Path ([IO.Path]::GetTempPath()) "windv-smoke-$PID"
Expand-Archive $Zip $folder
$launcher = Get-ChildItem $folder -Recurse -Filter WinDV.exe | Where-Object { $_.Directory.Name -ne 'app' }
Start-Process $launcher.FullName

$app = Wait-Until { Get-Process WinDV -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 -and $_.Path -like '*\app\*' } } 60
if (-not $app) { throw 'WinDV did not show a window.' }
try {
    $window = $auto::FromHandle($app.MainWindowHandle)
    $browse = Wait-Until { Find-Named $window 'Browse...' } 30
    if (-not $browse) { throw 'The Browse button was not found.' }
    Write-Host "::notice::WinDV $($app.MainModule.FileVersionInfo.ProductVersion) started: $((Get-Texts $window) -join ' | ')"

    # Other programs may have dialogs open too: only a new one counts.
    $before = @(Get-Dialogs | ForEach-Object { $_.Current.NativeWindowHandle })
    Invoke-Button $browse
    $dialog = Wait-Until { Get-Dialogs | Where-Object { $_.Current.NativeWindowHandle -notin $before -and $_.Current.Name -eq 'Select Folder' } } 40
    if (-not $dialog) { throw "Browse opened no dialog. On screen: $((Get-Texts $window) -join ' | ')" }
    Write-Host "::notice::Browse opened the dialog '$(@($dialog)[0].Current.Name)'"
    $app.Refresh()
    if ($app.HasExited) { throw 'WinDV has stopped.' }
} catch {
    Write-Host "::error::$($_.Exception.Message)"
    exit 1
} finally {
    Stop-Process -Id $app.Id -Force -ErrorAction SilentlyContinue
}
