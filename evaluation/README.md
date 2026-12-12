# Evaluation code

Scripts behind the evaluation in the MISO research paper. They test the wake word and the light rules without the robot.
This folder holds code only: no datasets, recordings, cloud readings or results.

| Script | What it does |
|---|---|
| `kws_port.py` | Python copy of the firmware's on-device wake-word stage (high-pass, 16 to 8 kHz, 256-point FFT, 20 mel bands, MFCC c1-c12, running cepstral mean removal, DTW with slope limits and free endpoints, teaching and threshold rules), written to match `miso_bot.ino` step by step |
| `get_speech_commands.py` | Downloads Google Speech Commands v0.02 (CC BY 4.0) |
| `kws_bench.py` | Benchmark of stage 1 on Speech Commands: "marvin"/"sheila" stand in for the name, taught with 3 recordings per speaker; same-voice and other-speaker negatives; real background noise at 20/10/5 dB; with and without cepstral mean removal; 5-speaker teaching |
| `kws_channel.py` | Microphone-change test: the name is taught through one frequency response and tested through another |
| `make_stimuli.ps1`, `fix_teach_zira.ps1` | Make the controlled test sentences with Windows text-to-speech (2 voices x 3 speaking rates); the sentences are in `stimuli.json` |
| `llm_verify.py` | Two-stage test: stage 1 scores every sentence, then the sentence goes to Gemini with the firmware's exact prompts |
| `llm_ablation.py` | The same sentences with another prompt (an address-strict variant) or another model |
| `get_raw.py` | Exports your own Firestore readings and events (needs your service-account key; the device key field is skipped) |
| `light_replay.py` | Runs the old and the log-domain light rules over every recorded light reading |
| `basc_sim.py` | Budget-adaptive self-calibration (BASC) of the wake-word sensitivity, tested by trace-driven simulation on the measured (stage-1 score, LLM verdict) pairs: quiet, busy, noisy and changing rooms, against fixed settings |
| `hw_validation.py` | Hardware validation from the robot's own cloud logs: upload completeness and timing, Wi-Fi signal, sensor availability, knock events vs the Wi-Fi knock counter, dark-sleep events vs light readings |
| `device_bench/` + `hil_bench.py` | On-device validation on a bare ESP32-S3: the firmware's wake-word code (copied unchanged) and BASC run on the chip while the laptop streams recorded inputs over USB; the chip can also send the Gemini verify-and-answer request itself over Wi-Fi. `hil_make_header.py` writes the request into `gemini_req.h`; `hil_report.py` summarizes |
| `kws_report.py` | Statistics (EER, AUC, DET points, Wilson intervals, cascade acceptance, knock-threshold model) written to `results/summary.json` |

## Running

```
pip install numpy scipy requests matplotlib
python get_speech_commands.py --all                     # about 2.3 GB
python kws_bench.py <speech_commands_dir>
python kws_channel.py <speech_commands_dir>
powershell -File make_stimuli.ps1; powershell -File fix_teach_zira.ps1
set GEMINI_API_KEY=...                                  # your own key; it is read from the environment, never stored
python llm_verify.py <stimuli_dir>                      # resumes if interrupted
python llm_ablation.py <stimuli_dir> --model gemini-flash-lite-latest --prompts P_strict --conds David_r0
python kws_report.py
```

The noise clips come from the Speech Commands folder (`SPEECH_COMMANDS_DIR`, default `~\datasets\speech_commands_v0.02`).
The Gemini free tier allows a limited number of requests per day and model; `llm_verify.py` and `llm_ablation.py` save
after every answer and continue where they stopped. The light replay and the knock model need the robot's own cloud
readings and logs, which are not published here.
