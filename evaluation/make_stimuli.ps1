# Render stimuli.json with the Windows desktop voices (16 kHz, 16-bit, mono) into <out>\<voice>_<rate>\<class>_<nn>.wav
param([string]$Out = "$env:USERPROFILE\datasets\miso_stimuli")
Add-Type -AssemblyName System.Speech
$j = Get-Content (Join-Path $PSScriptRoot "stimuli.json") -Raw -Encoding UTF8 | ConvertFrom-Json
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$n = 0
foreach ($voice in @("Microsoft David Desktop", "Microsoft Zira Desktop")) {
  foreach ($rate in @(-2, 0, 2)) {
    $tag = ($voice.Split(" ")[1]) + "_r" + $rate
    $dir = Join-Path $Out $tag
    New-Item -ItemType Directory -Force $dir | Out-Null
    foreach ($cls in @("warmup", "teach","addressed", "mentioned", "food", "alike", "none")) {
      $i = 0
      foreach ($t in $j.$cls) {
        $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
        $s.SelectVoice($voice); $s.Rate = $rate
        # teaching recordings: vary the rate a little, as a person repeating the name would
        if ($cls -eq "teach") { $s.Rate = [Math]::Max(-10, [Math]::Min(10, $rate + @(-1, 0, 1, 0, -1)[$i])) }
        $f = Join-Path $dir ("{0}_{1:D2}.wav" -f $cls, $i)
        $s.SetOutputToWaveFile($f, $fmt); $s.Speak($t); $s.Dispose()
        $i++; $n++
      }
    }
  }
}
"rendered $n files"
