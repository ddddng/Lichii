

New-Item -ItemType Directory out -Force | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing, UIAutomationClient, UIAutomationTypes
Add-Type -Namespace Win -Name Mouse -MemberDefinition '[DllImport("user32.dll")] public static extern void mouse_event(uint flags, int x, int y, uint data, System.IntPtr extra);'

function Shot($name) {
  $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $i = New-Object Drawing.Bitmap $b.Width, $b.Height
  [Drawing.Graphics]::FromImage($i).CopyFromScreen($b.Location, [Drawing.Point]::Empty, $b.Size)
  $i.Save("$PWD\out\$name.png")
}

function Elements {
  $root = [Windows.Automation.AutomationElement]::RootElement
  foreach ($process in @(Get-Process lichii -ErrorAction SilentlyContinue)) {
    $mine = New-Object Windows.Automation.PropertyCondition([Windows.Automation.AutomationElement]::ProcessIdProperty, $process.Id)
    foreach ($window in $root.FindAll('Children', $mine)) {
      $window
      $window.FindAll('Descendants', [Windows.Automation.Condition]::TrueCondition)
    }
  }
}

function Dump {
  Elements | ForEach-Object { $_.Current } | Where-Object { $_.Name -and -not $_.IsOffscreen } |
    Select-Object -First 300 | ForEach-Object { "  $($_.ControlType.ProgrammaticName) '$($_.Name)' $($_.BoundingRectangle)" }
}

function Click($name, $type) {
  foreach ($try in 1..10) {
    $found = Elements | Where-Object {
      $c = $_.Current
      -not $c.IsOffscreen -and $c.BoundingRectangle.Width -gt 0 -and
      (($name -and $c.Name -like $name) -or ($type -and $c.ControlType.ProgrammaticName -eq $type))
    } | Select-Object -Last 1
    if ($found) {
      $r = $found.Current.BoundingRectangle
      Write-Host "click $name $type at $r"
      [Windows.Forms.Cursor]::Position = New-Object Drawing.Point ([int]($r.X + $r.Width / 2)), ([int]($r.Y + $r.Height / 2))
      Start-Sleep -Milliseconds 300
      [Win.Mouse]::mouse_event(2, 0, 0, 0, [IntPtr]::Zero)
      [Win.Mouse]::mouse_event(4, 0, 0, 0, [IntPtr]::Zero)
      Start-Sleep 1
      return $true
    }
    Start-Sleep 1
  }
  Write-Host "not found: $name $type"
  return $false
}

function OpenSettings($search) {
  [Windows.Forms.SendKeys]::SendWait('^,')
  Start-Sleep 5
  Click 'Search settings' | Out-Null
  [Windows.Forms.SendKeys]::SendWait($search)
  Start-Sleep 3
}

# The key in a record allows deleting the report, so it is never printed.
function Records {
  foreach ($file in Get-ChildItem $queue -Filter *.json -ErrorAction SilentlyContinue) {
    $record = Get-Content $file.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
    "$($file.Name) id=$($record.id) queued=$($record.queued) sent=$($record.sent)"
  }
}
