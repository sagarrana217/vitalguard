# Generate one WAV per scene from scenes.json and write durations.json
param([string]$Voice = "Microsoft David Desktop", [int]$Rate = 0)
Add-Type -AssemblyName System.Speech
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$out = Join-Path $here "build"
New-Item -ItemType Directory -Force $out | Out-Null
$scenes = Get-Content (Join-Path $here "scenes.json") -Raw | ConvertFrom-Json
$durs = @{}
foreach ($s in $scenes) {
    $syn = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $syn.SelectVoice($Voice)
    $syn.Rate = $Rate
    $wav = Join-Path $out ("say_" + $s.id + ".wav")
    $fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(22050, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
    $syn.SetOutputToWaveFile($wav, $fmt)
    $syn.Speak($s.say)
    $syn.Dispose()
    $bytes = (Get-Item $wav).Length - 44
    $durs[$s.id] = [math]::Round($bytes / (22050 * 2), 2)
}
$durs | ConvertTo-Json | Set-Content -Encoding ascii (Join-Path $out "durations.json")
$durs.GetEnumerator() | Sort-Object Name | % { "{0,-8} {1,6}s" -f $_.Name, $_.Value }
"total: " + ($durs.Values | Measure-Object -Sum).Sum
