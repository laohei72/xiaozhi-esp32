# DFPlayer TF-card song index generator

This PC-side utility scans the TF-card music library on \`E:\\\` and creates a UTF-8 JSON index. It does not read or write the TF card and does not communicate with the ESP32.

## Expected directory and file names

- Top-level music directory: \`两位数字-目录名称\`, for example \`01-cijiumen\`.
- MP3 file: \`三位数字-歌曲名称.mp3\`, for example \`004-小米儿Slap-辞·九门回忆 (（越南语版）).mp3\`.
- Folder number must be 01-99.
- Track number must be 001-255.
- The complete title after the first hyphen is retained as-is, including Chinese, English, spaces, hyphens, and parentheses.
- Unrelated folders directly under \`E:\\\` are ignored. Non-MP3 files are ignored.

The numeric prefixes are copied into the index as the DFPlayer folder and track numbers. The generator does not infer numbering from Windows directory enumeration order.

## Run

Run from the repository root in PowerShell:

\`\`\`powershell
python tools/music_index/generate_index.py
\`\`\`

The default source is \`E:\\\`. The output is:

\`\`\`text
tools/music_index/song_index.json
\`\`\`

Check the card layout without creating or replacing the JSON:

\`\`\`powershell
python tools/music_index/generate_index.py --check-only
\`\`\`

Use a different source or output path if needed:

\`\`\`powershell
python tools/music_index/generate_index.py --root "E:\\" --output "D:\\temp\\song_index.json"
\`\`\`

## Safety behavior

- Duplicate folder numbers and duplicate track numbers within a folder are errors.
- MP3 files in a numbered music folder that do not match the required filename format are errors.
- Out-of-range folder or track numbers are errors.
- If any error is found, the generator exits unsuccessfully and does not create or overwrite the output index.
- A successful output is written to a temporary file first and then atomically replaces the target file.
- The generated JSON is ignored by Git because it is specific to the user's TF-card contents.

This is only the first stage of the song-name index workflow. Uploading the generated file to LittleFS and querying it from the ESP32 are separate later stages; this utility does not modify firmware.

## Run the generator tests

From the repository root:

```powershell
python -m unittest tools.music_index.test_generate_index
```
