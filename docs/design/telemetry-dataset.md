# The telemetry data set (S1)

Date: 2026-12-26. **Status: draft. Normal recording has started. The owner agreed to the fault runs on
2026-12-26, a pilot of ten episodes first (`docs/experiments/2026-12-26-s1-pilot.md`).** Format: `docs/design/telemetry-format.md`.

## What it is for

Teach an encoder what this system looks like, normal and not, so that S2 can test "vectors + fact sheet" against
"fact sheet". It must not become a set in which the answer can be read from something that has nothing to do with
the fault.

## Parts

| Part | Content | Amount (target) | Label |
|---|---|---|---|
| normal | the product as it runs: idle, camera on, a peer coming and going, restarts, reboots, agentd's own model loading | 7 days | none; which activity was going on |
| busy but fine | harmless load: a file copy, a short CPU burst, logins, a journal vacuum, a new unrelated service, a restart by hand | 100 episodes | "nothing wrong", with what was done |
| faults | the families below, one or two at a time | 300 episodes | what was injected, on which unit, when, how strongly |

"Busy but fine" is a third of the episodes on purpose. In C2, P1 and the fact-sheet run, blaming whatever is large or new
was the model's typical mistake.

## Fault families

From what exists already: `demo-worker` (CPU, memory, crash, dead dependency), simapp's scenarios (crash, slow, leak,
hang, misleading log) and the changes a harness makes from outside (interface down, volume full, camera daemon
stopped, clock not synchronised).

- **Not used:** the 12 C2 faults and the held-out sets of E2 and C1. C3's faults are written later by someone who
  has not seen this document's episodes.
- Parameters are drawn at random (strength, onset, duration), with the seed committed before the run.
- Weak versions are included: a leak of 1 MiB a minute, a hog at 20 % of a core. They are what an
  encoder should see and a threshold does not.

## Shortcuts to close

| Shortcut | Countermeasure |
|---|---|
| "a unit called demo-* exists, so it is guilty" | the test units run in normal episodes too, idle; their names are drawn from a list of ordinary names per episode |
| the harness's own SSH logins mark an episode | a script on the board runs the episodes; logins also happen in normal ones |
| the fault always starts at the same place in the window | the end of the window is drawn between 30 s and 10 min after the onset |
| time since boot | episodes run at different ages of the boot; age is not a feature |
| agentd's reaction (model loading) follows every fault | half of the episodes run with agentd's monitors as they are, half with the model disabled |
| agentd's own log lines and the model service's start tell that agentd has already noticed (pilot: 20 lines become 56–789) | the log and state values of agentd, the model service and the helper are masked, in training and in use |
| slot number | slots 2–15 are shuffled in training |

A check before training: a simple classifier on the unit names, the slot order and the number of services alone must
stay at chance.

## Labels and text

- **Labels come from the injector's plan and its log,** never from agentd's verdict: unit, family, strength, onset, end.
- **Text descriptions** for the alignment step are written by a program from the raw record and the label ("X's
  memory grew from 40 to 190 MiB in 6 minutes; it was restarted once"). Several wordings per fact. No language
  model writes them, so they cannot contain an invented fact.

## Splits

- By **episode**, never by window: windows of one episode overlap.
- 70 / 15 / 15 for training, development and test. Two families are left out of training entirely and appear only in the test
  part: that number says whether it notices what it was not taught.
- Frozen with a manifest (file names, SHA-256, seed, versions of agentd and simapp) before S2 starts. The recordings
  stay outside the repository; the manifest and the injection plan go in.

## Order

1. Recorder on the board, normal data (started 2026-12-26).
2. The episode runner on the board with its plan, a dry run, then a pilot of 10 episodes in daytime.
3. From the pilot: is 5 s fine enough (the same faults at 1 s), and is each fault visible in the windows at all? A fault that
   leaves no trace in the features is reported as such, not trained on. **Done 2026-12-26: 5 s is enough, 9 of 9 visible.**
4. The full runs at night (owner's yes 2026-12-26), the first one alone. About 12 minutes an episode, so some 40 a night: 10 nights.
5. Descriptions, shortcut check, splits, manifest.

## Harmless, but with an effect (settled, owner 2026-12-30)

A strong CPU burst lowers the application's frame rate while it lasts (3 of the first 5, `docs/experiments/2026-12-27-s1-nights.md`). Rule for every harmless episode alike, applied by the program
that writes the descriptions, from the application's own warnings and not by hand:

- the application gave a warning that comes from the activity: the description says what ran, what it did to the application, and that it ended by itself;
- it gave none: "nothing wrong", with what was done;
- the usual messages of a restart by hand and the misleading log line are described as what they are, not as an effect;
- all of them stay in the harmless part, none is left out.
