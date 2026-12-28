"""Judges what the fake server received."""
import json, sys
name, r = sys.argv[1], json.load(open(sys.argv[2]))
bad = 0
def check(ok, text):
    global bad
    print("    %s %s" % ("ok  " if ok else "FAIL", text)); bad += not ok
if name.endswith("test"):
    check(r["video"] == 0 and r["audio"] == 0, "rehearsal never sends the game")
else:
    fps = 30 if name == "live30" else 60
    check(r["framerate"] == fps, "server is told %d fps (%g kb/s)" % (r["framerate"], r["videodatarate"]))
    check(r["seq_v"] == 1 and r["seq_a"] == 1, "one header per track")
    sec = (r["last_v"] - r["first_v"]) / 1000
    # When the recorder starts again the picture waits for the sound already sent (it runs up to 50 ms ahead)
    stops = 2.4 if "audio_late" in name else 0 # twice 1.2 s of sound without a picture
    check(sec > 17 and abs((r["video"] - 1) / (sec - stops) - fps) < fps * 0.01, "%.2f fps for %.1f s" % ((r["video"] - 1) / (sec - stops), sec))
    check(r["back"] == 0, "timestamps never go back")
    check(r["max_gap_v"] <= 1000 // fps + 3 + stops * 500 + (50 if "switch" in name else 0), "largest gap %d ms" % r["max_gap_v"])
    check(abs(r["last_v"] - r["last_a"]) < 120, "sound and picture end together (%d ms)" % (r["last_v"] - r["last_a"]))
    if "huge" in name: check(r["max_frame"] > 400000, "a 450 KB picture arrives whole")
sys.exit(bad != 0)
