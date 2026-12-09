Episode 0: CLAUDE.md vs. the problem memo (Sep 23)

Prompt: What do you think about the CLAUDE.MD file after reading the problem memo?

Notes: I had just pushed the first version of the problem memo and wanted to know whether our CLAUDE.md was actually about our project or just generic. Claude said it was "a solid general template for an embedded C project" but that nothing in it made it Orchid Sitter. The biggest gap was that it never mentioned our two mechanisms (E, multi-process, and D, crash-consistent storage), which are the most heavily graded part. It also said the memo's main risk (a sensor going bad) had no rule behind it, so nothing told the agent to range check readings or mark a sensor degraded instead of silently using bad data. It also caught a hardware fact I didn't know: the "TCL555I" in our memo is the timer chip on the soil probe's board, the probe is analog, and the Pi has no ADC, so we needed something like an ADS1115, so we ended up buying it. Most of these suggestions ended up in our CLAUDE.md later (the child contract, the degrade/recover rule, the hardware evidence rule).

Episode 1: UserInterface, Revised diff (Dec 9):  

Prompt: Look in DESIGN.md. I want to build a user interface that serves status and recommendations on the LAN. Build a UI so anyone can interact with the orchid monitoring system.

Notes: The diff wrote a pretty solid plan the first time. I did want some changes though. I told Claude to drop the fsyncs on status.json because it can eat into S1 latency targets and wear the card. After this, Claude suggested keeping status.json completely off the SD card entirely and I agreed.

Episode 2: Problem memo vs. the spec (Dec 2)

Prompt: Read over our problem memo, we want it to match the spec. Let me know if I should add anything. Don't add anything yourself, just let me know if i should change anything

Notes: Claude couldn't find the spec in the repo, so it compared the memo against DESIGN.md and CLAUDE.md instead and told me that's what it did. I should have given it the spec from the start. I pointed it at CS370-TermProject.pdf in my downloads and asked it to explain something I didn't understand: how all three sensors share I2C bus 1 and how one bus lockup could take out all of them. It explained that I2C is just two shared wires (SDA on GPIO2, SCL on GPIO3, /dev/i2c-1) and the Pi tells the devices apart only by address (VEML7700 0x10, SHT40 0x44, ADS1115 0x48). If one device holds the data line low, every device on the bus is stuck.

Episode 3: Problem memo, Rejected diff (Dec 2)

Prompt: I've applied everything that I wanted to. Fix typos and let me know if anything I wrote doesn't match the spec and I should change it.

Notes: Claude fixed three typos ("oculd", "Precisiion", "Mositure") and didn't touch any of my wording, which is what I asked for. Then it listed where the memo still didn't match the spec. The main one was the phone-app argument. My line said an app can't "detect the humidity of a plant," and Claude pointed out a grader could just say a phone can get room humidity from a weather service. It proposed replacing it with: "A phone app can't do this because it has no way to measure how wet the potting mix around the roots is, and it isn't watching at 3 a.m." It also wanted me to cut the "a friend, family member, or even one of you" line because it read like the prompt, and to trim the risk down to one.

Prompt: For 1 and 2, I named myself as the person to put the device in front of and removed the phone-app argument. For 3, revise it by keeping the explanation of what the sensors are doing but add their name. For 4, I removed the second part of the risk because I don't think its necessary. For 5, could you add what a phalaeonopsis typically costs in colorado?

Notes: This is where I rejected the diff. Instead of taking Claude's rewrite, I deleted the phone-app argument completely because I didn't think the memo needed it and I was trying to keep it to one page. I also made my own call on the risk and cut its second half instead of using Claude's version. Claude made the edits I asked for. It added the sensor names and a $15–$50 price range, and it told me it couldn't find a Colorado store that posts prices, so the range came from online sellers, and I verified this claim. They sell for $15-$50 depending on size and location where the plant is bought mainly.

Episode 4: Review of Seth's analysis and hub code, review of a partner's work (Dec 8)   

Prompt: Can you do an adversarial review of src/analysis/analysis.c, analysis_load.c, tests/test_analysis.c and the hub.c/hub_core.c changes, checked against our CLAUDE.md rules. No code changes, and no finding without exact lines.

Notes: Claude read all of Seth's new code and ran the full suite in WSL (Fedora, gcc 15.2): make, make test and make asan all passed, including the new test_analysis. It checked our CLAUDE.md rules one by one:
- no VLAs (the m[N]/v[N] arrays use a #define)
- every syscall in the loader has a logged error path
- the new timerfd is closed in hub.c's cleanup
- nothing in analysis/ touches the network or a pretrained model; it's our own VPD fit
- the calibration ordering is fine: the loader stores raw volts, and moisture is computed at run time with whatever calibration -W/-D set
The one loader branch with no test was the one that seeks into a file bigger than the 7-day tail and skips the partial first line. Instead of just saying it looked right, Claude wrote a throwaway program (in its scratchpad, not the repo) with a 7.8 MB soil.csv: 120,000 old rows plus 10 recent ones. Under ASan the loader fed exactly the 10 recent rows, dropped none and took 180 ms. No real bugs found. Smaller things to bring to Seth:
- The comment in hub_core.c says a restart "rebuilds the same state", but the CSV stores temp/RH at 2 decimals and volts at 4, so a restarted hub sees slightly rounded values. That's harmless, but the comment overclaims.
- The big-file path should get a real test in test_analysis.c.
- analysis_load.c includes hub_core.h while hub_core.h includes analysis.h, so the two modules depend on each other.
Seth did a good job on his code as it didn't break CLAUDE.md rules and our project is working consistently.

Episode 5: Debugging the soil probe on the Pi, tool-output debugging loop (Seth's session, from his shared transcript)

Prompt: Error: Could not open file /dev/i2c-1' or /dev/i2c/1': No such file or directory

Notes: This was Seth's hardware session wiring the SHT40 and the ADS1115 (with the soil probe on A0) onto I2C bus 1. Claude said the error wasn't a wiring problem: /dev/i2c-1 only exists once I2C is enabled, so the fix was raspi-config (or dtparam=i2c_arm=on in config.txt plus i2c-dev in /etc/modules). After that, i2cdetect ran but showed only dashes. Claude reasoned that since neither device showed up, the problem was something they share (power, ground, SDA/SCL), and one of its checks was the header pins. Seth's were only pushed through the holes, not soldered, and Claude explained that they only touch at a point or two, so the board can look wired and still not work.

Prompt: Theres no way to get a raw reading from CLI, I need a script?

Notes: Claude gave raw i2ctransfer commands so we could see exactly what each chip sent back without a Python library in the way. For the SHT40 it was write 0xFD to 0x44, then read 6 bytes. For the ADS1115 it was write config 0xC3 0x83 to register 0x01 at 0x48, then read 2 bytes from register 0x00 (0.000125 V per count). The SHT40 came back right away: 0x5b 0x31 0x88 0x73 0xe6 0xf0 converts to 17.3 °C and 50.6 % RH, which is a normal room reading, so the bus was fine.

The soil probe was the real bug. With the probe dry, the ADS1115 gave 0x15 0x6c (0.69 V), 0x12 0x46 (0.58 V), 0x14 0xbf (0.66 V on the windowsill) and 0x12 0xb3 (0.60 V held in the air). Claude flagged that a dry probe on 3.3 V should read above about 1.5 V, so there was almost no room left for wet. It ranked the likely causes: no power to the probe, AOUT not touching A0, or an NE555 chip instead of a TLC555. Then Seth got 0x50 0xbc = 2.58 V dry and 0x12 0x1c = 0.58 V wet and said his theory was a bad wire connection. The best part of the loop was what came next. Claude didn't just accept 2.58/0.58 as the calibration. It pointed out that the 0.58 V "wet" reading was almost exactly what we got during the bad-connection period, so it could be the wire dropping out again, not water. It asked for a dry -> wet -> dry-again test while wiggling the wires.

Prompt: 0x54 0x73, 0x20 0x32, 0x54 0x4d  Dry, wet, dry again. This time im more confident about the connection.

Notes: That came out as 2.70 V dry, 1.03 V wet and 2.70 V dry again. The two dry readings matched, so the connection was stable, and the 1.03 V wet reading showed the earlier 0.58 V was the loose wire and not water. The final calibration was DRY_V = 2.70 and WET_V = 1.03. Working from raw bytes meant every step was based on a real reading instead of a guess. Claude being skeptical of a number that matched the known-bad state stopped us from putting a broken calibration into the analysis. One thing to note: this session was on a Pi 3B+, not the Pi 4 we're targeting. That doesn't change anything for I2C bus 1 (same pins 3 and 5).