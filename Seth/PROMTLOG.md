# Prompt Log

## Episode 1

**Prompt:**
"I would like a plan for the analysis module. Focus for this one is to keep it lightweight and simple. More functionality can be built out as needed, but I want a simple and robust engine."
**Response:**
Claude came back with a plan for the analysis, including the amount of history to keep (8 days), and the ability to rebuild from the csv on crash/restart.
**Result:**
I revised the plan to include csv history on every start, so that if the process were stopped and restarted manually it could preserve history and use it for analysis. I also changed the history length to 7 days, to reflect the weekly schedule most of us base our lives around.

## Episode 2

**Prompt:**
Execute building the analysis into the hub
**Response:**
Claude wanted to exeucte a bash script to change files while writing code for the analysis. This in spite of doing just fine using the normal method to write everything else.
**Result:**
I rejected this, as it circumvents the normal diff approach to editing files. I should have added a rule to CLAUDE.md about this but it slipped my mind.

## Episode 3

**Prompt:**
"Ok, how can I get a reading from the sensor?"
**Response:**
Claude gave me a python script
**Back & Forth:**
Me: "Theres no way to get a raw reading from CLI, I need a script?"
Claude: "You can, with i2ctransfer from i2c-tools"
<code> i2ctransfer -y 1 w3@0x48 0x01 0xC3 0x83
i2ctransfer -y 1 w1@0x48 0x00 r2
</code>
*Testing the ADS sensor gave me an anomalous reading, 0.6V in dry air, the opposite of expected.* 
Me: "0x14 0xbf
0x12 0xb3
What about these two? The difference is sitting on a windowsill vs held up in the air"
Claude: The problem is that these are dry readings. A dry sensor should give its highest voltage, typically somewhere above 1.5 V on 3.3V power, and yours is sitting around 0.6 V. That leaves very little room to go lower when it gets wet. So something is off. In order of likelihood:

The sensor isn't getting proper power. If you have a multimeter, measure between the sensor's VCC and GND pins while it's running. You should see about 3.3 V. If it's much lower or zero, check those two wires and the breadboard rail gap.
AOUT isn't making contact with A0. Pull the AOUT wire out and run the ADS command again. If the reading stays roughly the same, A0 was reading nothing, and the wire or its connection is the problem.
*I checked the connection and made some adjustments to the wiring.*
Me: 0x54 0x73, 0x20 0x32, 0x54 0x4d
Dry, wet, dry again. This time im more confident about the connection.
Claude: That looks good, and it confirms your theory:

Dry: 0x5473 = 21619 → 2.70 V
Wet: 0x2032 = 8242 → 1.03 V
Dry again: 0x544d = 21581 → 2.70 V

The two dry readings match almost exactly, so the connection is now stable.
**Result:**
I determined that the connection was unstable, fixed it temporarily with Claudes help, and soldered the connection later for permanance.

## Episode 4

**Prompt:**
"Lets take a look at the hub. What still needs to be completed? Design a plan for completing the hub, and explain any neccessary adjustments to the plan or existing code."
**Response:** Claude made a plan for finishing the hub as well as building out the analysis, which I did not want at the current moment. I revised the instruction to ignore analysis and focus on the smallest changes that would complete the data-handling aspect of the hub.
**Result:**
Claude returned with a plan that satisfied my requirements and we proceeded.

## Episode 5

**Prompt:**
"Make a failure mode table for each component" (From DESIGN.md)
**Response:**
Claude wanted to change DESIGN to reflect the failure mode table, but I did not want any edits to be made at that point, and just wanted a simple breakdown plan of what it thought so I could review its work.
**Result:**
I rejected the change because it made edits I did not want at that moment.

## Episode 6

**Prompt:**
"Can you come up with an evaluation plan (The measurements we will take, each with its method and its target)?" (From DESIGN.MD, no edits)
**Response:**
I didn't touch DESIGN.md, since you rejected that edit. Here's a plan that uses the timings and log events already in the code. I can add it as a section of DESIGN.md if you want.
*Claude gave me a detailed table documenting failure modes*
**Result:**
I accepted this breakdown and used it for documentation outside of the repo. At some point the same table was added to DESIGN.md, but I don't remember when exactly that happened.
