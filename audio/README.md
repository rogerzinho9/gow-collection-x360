# Audio backend

The planned backend adapts Vita NGS output to the PCM queue in `xsdk/audio.h`. ATRAC9 decoding will run in software;
mixing cost and timing must be measured on the console before enabling game audio by default.
