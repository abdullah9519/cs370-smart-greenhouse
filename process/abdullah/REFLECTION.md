# REFLECTION — Abdullah Alshahrani

## What happened
Halfway through the project our third teammate stopped answering and
kept all the hardware: the Pi and every sensor. Awwad and I had to
decide fast whether to wait or rebuild. We rebuilt. I wrote a simulator
behind a hardware abstraction layer so the rest of the system could run
as if real sensors were there, and we labeled every synthetic reading
SIMULATED so nobody could mistake it for real data. My parts were the
simulator and scenarios (B1), the sensor worker processes (B2), the
analysis engine (B3), the greenhousectl CLI (B4) and the
detection-accuracy evaluation (B5).

## What worked
Agreeing on the contract first (docs/CONTRACT.md) is what let two
people finish a three-person project. Awwad and I worked on separate
branches, and when things didn't fit together, the problem was almost
always a line in the contract we could point to and fix. Making the
agent plan before it coded, and prove every fix with a failing test,
caught bugs I would have missed: event injection said "success" for an
event every worker rejected, and my analysis raised a false alarm after
every watering when the simulation ran fast.

## Where I had to watch the agent
The agent was good at code and tests. It was worse at documents. It
wrote that a 48 h soak was running when our plan was about 15 h, and
the real soak stopped at 6.7 h when the lab machine rebooted. It also
wrote Awwad's agreement in my words in the contract. I learned to make
it point to the code, the logs or git for every claim, and to say
plainly what it ran versus what I did. Writing my PROMPTLOG honestly
showed me how much I relied on its reviews instead of reading code
myself.

## What the evaluation taught me
B5 is the part I'm proudest of. When a faulty sensor spiked, the
single-threshold baseline raised hundreds of false plant alerts and our
analysis raised none, which is exactly why one threshold isn't enough.
It also showed real weaknesses: slow and downward soil drift go
unnoticed, and SOIL_DRYING precision is low because our gray-zone rule
didn't match where the simulated owner waters. I kept the rule we set
before the results, because changing it afterward would have been
tuning to the numbers.

## What I'd do differently
Tell the course staff the day we lost the hardware, not keep going on
our own. Start the soak days earlier; our tooling was ready after the
deadline, so we never got near 48 hours. Commit in small pieces from
day one. And read my partner's code myself, not just the agent's
review of it.
