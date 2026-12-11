# The Zira voice ignores the punctuation that made the five teaching renditions differ (teach_00 = teach_04,
# teach_01 = teach_03), so its teaching clips are re-rendered at rate offsets -2..+2 to give five distinct recordings.
param([string]$Out = "$env:USERPROFILE\datasets\miso_stimuli")
Add-Type -AssemblyName System.Speech
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
$texts = @("Meeso.", "Meeso!", "Meeso?", "Meeso.", "Meeso!")
foreach ($rate in @(-2, 0, 2)) {
  $dir = Join-Path $Out ("Zira_r" + $rate)
  for ($i = 0; $i -lt 5; $i++) {
    $s = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $s.SelectVoice("Microsoft Zira Desktop"); $s.Rate = [Math]::Max(-10, [Math]::Min(10, $rate + @(-2, -1, 0, 1, 2)[$i]))
    $s.SetOutputToWaveFile((Join-Path $dir ("teach_{0:D2}.wav" -f $i)), $fmt); $s.Speak($texts[$i]); $s.Dispose()
  }
}
"re-rendered Zira teaching clips"
