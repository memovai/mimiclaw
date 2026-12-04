# Slotted Memory: a memory representation priced for the radio

Design note for RQ2a (thesis Chapter 4, `ch6-context-compaction.tex`).
Status: design + first implementation on `feat/slotted-memory`.

## 1. The problem with the current design

MimiClaw stores long-term memory as one Markdown file that the model edits
(`/spiffs/memory/MEMORY.md`) plus one append-only note file per day. The
context builder loads a fixed 4 KB window of each into every system prompt.

Three things are wrong with this, and the first two are bugs.

1. **The memory window is the head of the file.** `context_builder.c` reads
   `MEMORY.md` into a 4096-byte buffer with `fread`. Once the file exceeds
   4 KB, everything after the first 4 KB is invisible, permanently, with no
   marker. The agent keeps writing memory it can never read back.
2. **The prompt assembly is not bounds-checked.** Every append uses
   `off += snprintf(buf + off, size - off, ...)`. `snprintf` returns the
   length it *would* have written, so `off` can exceed `size`; `size - off`
   is then a `size_t` underflow and the next append is handed a huge length.
   The thesis currently claims every append is bounds-checked. It is not.
3. **Memory size is O(history).** The model appends facts as it learns them,
   so the file grows monotonically while the window that reads it stays
   fixed. Growth is unbounded and the useful fraction falls over time.

## 2. The observation that sets the objective function

On a server, memory is a **storage** cost: write once, pay once, retrieve on
demand.

On this device the memory that enters the system prompt is re-uploaded on
**every model call of every turn**, for the life of the agent. A fact stored
once is transmitted thousands of times. Memory here is a **recurring radio
cost**.

That inverts what "efficient memory" means:

- **Flash is abundant** (16 MB, of which ~12 MB is SPIFFS). Compressing
  bytes on flash buys nothing.
- **The rendered prompt block is the scarce resource.** The objective is
  task-relevant information per rendered byte, per call.

Server memory systems (mem0, Memobase, Zep, MemGPT) optimise storage
footprint and retrieval latency. This design optimises **bytes-per-prompt-call**.
That is a different objective function, and it is what makes the mechanism
below device-specific rather than a port of an existing system.

A second device-only cost follows: SPIFFS has a finite write life, so *how
often* memory is written to flash is itself a resource to budget.

Two cautions on this objective, both established after the fact and recorded
here so the sections below are read against them rather than as support for it.

The benchmark as run does not exercise it. Answering from the whole store is
what makes the comparison with mem0 about the representation rather than about
retrieval, and it is what their own evaluation does for their backend. It also
means no prompt allowance is being enforced, so nothing in section 7b measures
bytes-per-prompt-call. The budget arm does, and until it has run the efficiency
claim rests on the store being small, not on it having been paid for.

And the exchange rate is not favourable in the direction one would hope.
Across ten conversations the store ranged over 2.7x, from 6.2 KB to 16.5 KB,
with a correlation to accuracy of -0.004. Fewer bytes for the same answers is
still the right thing to want on a device that re-uploads them every call. But
it is a claim about cost at fixed quality, not a claim that spending more would
have bought more, and the two are easy to conflate.

## 3. What we take from Memobase, and what we do not

[Memobase](https://github.com/memodb-io/memobase) is the closest server-side
design: a structured user profile of `topic → sub_topic → content` slots, a
separate event timeline, buffered ingestion that flushes on a token
threshold (`max_chat_blob_buffer_token_size: 1024`) or an idle interval
(`buffer_flush_interval: 3600`), and a `context()` API that renders memory
into a prompt under a token limit.

**Adopted:**

- profile as **typed slots**, not free text;
- **event timeline separate from the profile** (temporal questions go to
  events, stable attributes to slots);
- **buffered, batched extraction** to amortise the LLM calls that maintain
  memory;
- **budget-limited rendering** into the prompt.

**Rejected:** Postgres, Redis, FastAPI, async workers, and the unbounded
schema. Memobase does not cap slot count or per-slot size and does not
specify conflict-resolution semantics; on a server those can stay implicit.
Here they must be explicit, because the working set has to be provable at
build time (the fixed-core discipline of Chapter 3).

## 4. Design

### 4.1 Profile: fixed-arity typed slots, replace on update

One line-oriented file, `/spiffs/memory/profile.tsv`:

```
<key>\t<value>\t<updated_ts>\t<hits>\n
```

- `key`   — `topic.subtopic`, `[a-z0-9_.]`, ≤ 31 bytes
- `value` — ≤ 95 bytes, tabs/newlines sanitised out
- `updated_ts` — unix seconds, the basis of recency and of knowledge update
- `hits`  — times this slot has been rendered, for priority

Hard caps: **128 slots**, so the file is ≤ ~18 KB and the in-RAM table is a
single allocation made once at init and reused for the life of the system.

The decisive property: **an update replaces the slot in place.** Memory size
becomes **O(schema), not O(history)** — it does not grow with conversation
length. This is the whole fix for §1.3, and it is what makes a bounded
window sufficient rather than merely tolerable.

Timestamps give knowledge update for free: a newer value overwrites an older
one, so the store cannot hold two contradicting facts about the same slot.
(LongMemEval's `knowledge-update` category tests exactly this.)

### 4.2 Event log: append-only with decaying resolution

`/spiffs/memory/events.tsv`, `<ts>\t<text>\n`, newest rendered first.

Resolution decays with age: recent events are kept verbatim; events older
than a threshold are rolled up into one digest line per day carrying the
event count and the leading gists. Total size stays bounded.

This is structurally the same move as the chapter's L0–L3 compaction ladder,
applied to the time axis instead of the within-turn tool trace. The symmetry
is worth stating in the chapter: **compaction removes what the current turn
no longer needs; decay removes what past days no longer need.**

### 4.3 Budget-aware rendering

The context builder no longer reads the head of a file. It asks the profile
store for *at most N bytes*, and the store fills that budget by slot
priority, recomputed per turn against the current message:

```
score = 100 * lexical_overlap(query, key+value)   /* task relevance */
      +  recency_bucket(now - updated_ts)          /* 40 / 25 / 12 / 0  */
      +  class_weight(topic)                       /* static table      */
      +  2 * min(hits, 10)                         /* proven usefulness */
```

Integer arithmetic throughout, so the ranking is deterministic and testable
on the host. Slots are emitted in descending score as `- key: value` until
the budget is spent.

The same memory therefore renders differently for different turns. That is
the mechanism the chapter measures: a fixed byte budget spent on the slots
most likely to matter now, instead of whichever slots happen to sit at the
top of a file.

Rendering reuses the streaming discipline the data tools already established:
one bounded line buffer, one pass, bounded selection.

### 4.4 Buffered flush, and why it is a device contribution

Writes go to the in-RAM table and mark it dirty. Flash is written when a
dirty threshold is crossed, on an explicit flush, or at shutdown.

This buys two things a server design does not care about:

- **fewer cloud calls**, if extraction is batched with the flush rather than
  run every turn (each extraction is a model call, hence radio);
- **fewer flash writes**, which is wear on a part with a finite write life.

Flash writes per 100 turns is therefore a reported metric, not an
implementation detail.

### 4.5 Atomic flush

The flush writes `profile.tmp`, closes it, then `rename()`s it over
`profile.tsv`. SPIFFS supports rename, so a power loss mid-flush leaves
either the old file or the new one.

This closes a gap Chapter 3 names three times and never fixes: "the current
writers overwrite target files in place, with no rename step, journal, or
checksum." The slot store does have the rename step.

## 5. What "compression" means here

| approach | verdict |
|---|---|
| byte compression on flash (gzip et al.) | **No.** Flash is abundant; costs CPU; saves nothing on the wire. |
| **structural compression** (slots) | Intended as the main win. **Measurement did not support it** — see §6. |
| **terse rendering** (`work.role: SWE @ Acme` over prose) | Real, but small, and the markdown baseline is already terse once the model curates it. |
| semantic compression (model writes a summary) | What the baseline already does, at the cost of a cloud call it was going to make anyway. |

## 6. Measured outcome

### 6.1 On LoCoMo at realistic scale, the slot store wins decisively

conv-26 of LoCoMo, all 152 non-adversarial questions, Gemini 3.7 Flash on
device, graded with Memobase's ACCURACY_PROMPT, both arms on one firmware.

| category | L0 markdown | L3 slots | n |
|---|---|---|---|
| single-hop | 14.71 | **42.03** | 68 / 69 |
| multi-hop | 18.75 | **48.28** | 32 / 29 |
| open domain | 53.85 | **61.54** | 13 |
| temporal | 13.89 | **50.00** | 36 |
| **overall** | **18.79** | **46.94** | 149 / 147 |

The gap is 28.15 points, z = 5.16, p < 0.001. The slot store leads in every
category, and the result reproduces: an earlier pass on the same set gave
15.44 against 44.59.

The mechanism is the one §4.3 predicted. Both surfaces are capped, but
**markdown keeps the most recent bytes while slots spend the budget by
relevance**. Over nineteen sessions the baseline's early facts scroll out of
the tail window and become unreachable, which is why it collapses hardest on
single-hop and temporal recall, the two categories that ask for a specific
earlier fact.

For orientation only, and not comparable, since those are the full ten
conversations, a different judge model, and server systems with embedding
retrieval: Memobase 75.78, Mem0 66.88, OpenAI Memory, the ChatGPT product, 52.90.

### 6.1b The per-change iteration, and what it was worth

Between the two passes above, four changes were tried and measured. Paired on
the 144 questions both passes share, they moved 18 answers right and 16 wrong,
McNemar chi-square 0.03, **not significant**. The overall figure moved 44.59 to
46.94, inside noise.

| change | measured | kept |
|---|---|---|
| value starts with its date as YYYY-MM-DD | temporal 34.29 -> 50.00 | yes |
| record every distinct event under its own key | temporal subset 33.3 -> 47.1 | yes |
| declared vocabulary for stable attributes | +5.45 overall, not significant | yes |
| value cap 96 -> 160 bytes | 39.13 -> 29.17 | no |
| render budget 2048 -> 4096 | no change | no |
| memory_search past the budget | temporal 58.8 -> 45.5 | no |

Only the temporal gain is large enough to trust individually. The honest
summary is that **the representation is what wins, and the prompt-level
tuning on top of it is worth little**: the same 28-point gap over the baseline
appears with and without it.

The memory_search result is the instructive one. Retrieval past the budget was
built for the `written_not_rendered` bucket, which the diagnostic had already
shown to be two of eight failures against five for `rendered_not_used`. It made
things worse, and tracing a failure shows why: the store holds several
near-duplicate facts for one storyline (`caroline.adoption`, `adoption_event`,
`adoption_applied`, `adoption_mentor`, `adoption_interview`, five dates), so
surfacing more of them gives the model more ways to pick the wrong one. The
open problem is **disambiguation among stored facts, not retrieval of them**.

### 6.2 A smaller sample said the opposite, and was wrong

An earlier 24-question run, stratified to six questions per category, gave
L0 60.87 and L3 56.52 and led to a written conclusion that the design did not
beat the baseline. That conclusion was wrong, for two compounding reasons:

- **stratification distorted the weights.** The real distribution of this
  conversation is 68 single-hop, 36 temporal, 32 multi-hop and only 13 open
  domain. Giving each category six questions handed the one category both
  arms do well on the same weight as the largest category, and inflated both
  arms unequally.
- **at 24 questions each answer is worth 4.17 points**, so the reported gap
  was one question.

Everything concluded from that sample has been re-checked at 152 questions.
The record is kept here because the failure mode generalises: a stratified
sample of a benchmark whose categories differ in both size and difficulty
does not estimate that benchmark.

### 6.3 What held up, and what did not

Changes measured individually while iterating:

| change | effect | kept |
|---|---|---|
| a fact's value starts with its date as YYYY-MM-DD | large on temporal | yes |
| value cap 96 -> 160 bytes | 39.13 -> 29.17 at n=24 | no |
| render budget 2048 -> 4096 | no change | no |
| capture concrete specifics, both arms | folded into the regression | yes |

The value-cap result is the informative one and it survives the sample-size
correction as a design principle: **inside a fixed render budget, more facts
beats richer facts**, because a longer value simply displaces another fact.
This is also why the compact ISO date prefix works where a spelled-out date
in prose did not.

## 7. What the device runs showed

> **Read 7f first.** Sections 7b to 7e were measured while the device received
> 45% of every conversation, and the sections marked withdrawn below drew their
> conclusions from comparing that against offline calls that received all of it.
>
> **What stands, because it never went through the device path:**
>
> - the ranking arms of 7b.3: the whole store scores 40.46, the 30 nearest by
>   embedding 36.84, the 30 best by word overlap 34.87, at a fifth of the bytes
> - the growth regime of 7e: an append-only note file under a recency window
>   scores 0.66 at 34 times the budget, which is what bounded ranked storage is
>   for, and semantic ranking is what makes free-form usable under a budget
> - the full-context bound: 79.3 on conv-26 with the same prompt and judge, so
>   the answering stack is not the limit
>
> **What stands from the device path, measured after the fix:**
>
> - keyed slots on the whole conversation: 119 facts, 66.45 and 68.42 on two
>   runs of conv-26, against 40.79 truncated
> - the per-call trace in 7f.2


Measured on hardware with Gemini 2.5 Flash over the console harness
(`experiments/scripts/mem_bench.py`). Numbers land in `experiments/data/`.

**The L0 failure mode is not forgetting, it is a false claim of remembering.**
On the markdown baseline the planting turn routinely answers in a single model
call with no tool use at all, while saying it has saved the fact:

> plant (7.1 s): "Okay, Eric from Manchester! I've saved that information."
> probe: "I don't know your name yet. Your profile currently shows it as
> '(not set)'."

Persisting a fact at L0 costs the model two extra tool calls, `read_file` then
`edit_file`, and it frequently declines to spend them while still reporting
success. This is the specific barrier the slot store is meant to lower:
`memory_set` is one call and needs no read first.

Four measurement faults had to be fixed before any of this could be believed,
and they are worth recording because each one produced plausible numbers:

1. every phase shared one conversation id, and a plant plus six fillers is
   sixteen messages inside the twenty-message session window, so the probe
   could read the planted fact out of the history and memory was never
   exercised;
2. the reset called `session_clear` with no argument, which takes a chat id,
   so sessions were never actually cleared;
3. the memory tools were registered at every ladder level, so the L0 baseline
   could still call `memory_set` by hand and was not a baseline;
4. the L0 prompt had been shortened relative to the guidance the device ships
   with, which flattered every level above it.

A separate firmware fault was masking recall as failure: a model response
carrying neither text nor a tool call ended the turn as an error, and current
Gemini models emit one intermittently.

## 7b. The whole dataset, and where the remaining gap actually is

Running one conversation was the wrong unit. Its score moved about six points
between two runs of an identical configuration, which is larger than most of
the changes being tested, so nothing measured that way could be trusted. All
ten conversations and all 1540 questions are now the unit, which is what the
published numbers are measured on.

Against the mem0 paper's Table 1, weighted to this run's question mix:

| method | single | multi | open | temporal | overall |
| --- | --- | --- | --- | --- | --- |
| MimiClaw L3 | 33.65 | 36.88 | 33.33 | 42.37 | 36.04 |
| Mem0 | 67.13 | 51.15 | 72.93 | 55.51 | 62.14 |
| Zep | 61.70 | 41.35 | 76.60 | 49.31 | 56.32 |
| LangMem | 62.23 | 47.92 | 71.12 | 23.43 | 52.08 |
| OpenAI Memory | 63.79 | 42.92 | 62.29 | 21.71 | 51.10 |
| A-Mem | 39.79 | 18.85 | 54.05 | 49.91 | 38.95 |

The device is three points behind A-Mem overall, twenty ahead of OpenAI's
memory product on temporal, and eighteen ahead of A-Mem on multi-hop. The mem0
paper attributes OpenAI's temporal score to "missing timestamps in most
generated memories despite explicit prompting", which is the fault the dated
event log addresses and the one category where a bounded device store leads a
commercial system.

Single-hop is the whole of the remaining gap: 33.65 against everyone else's
sixty. Single-hop asks for one fact stated in one turn, so it is a measure of
extraction coverage and nothing else.

### 7b.1 Coverage responds to writing what is not there, not to writing more

> **Withdrawn.** Its device arms were built from 45% of each conversation; see 7f.

The share of questions answerable from the store at all, measured by showing a
judge the whole store and the gold answer:

| configuration | facts written | store bytes | answerable |
| --- | --- | --- | --- |
| value length told to the writer | 95 | 8903 | 47.37% |
| baseline, run 1 | 93 | 10019 | 50.00% |
| baseline, run 2 | 101 | 11197 | 44.08% |
| overlapped chunks | - | 11126 | 41.45% |
| topical segmentation | 128 | 13900 | 45.39% |
| **second pass shown the store** | **135** | **15150** | **57.89%** |

The first five say coverage does not respond to writing more: facts written
rise by a third and bytes by half, and coverage stays inside the band two runs
of the same configuration already span.

The last one says what the difference is. Topical segmentation and overlapped
chunks run extraction more often without telling it anything, so it returns
the salient content again and the long tail stays out. Showing the writer what
is already stored and asking only for what is missing writes about the same
number of extra facts and moves coverage by eleven points, past the top of the
baseline range. Redundant facts are what does not help; facts chosen against
the store do.

This also qualifies the byte result in section 7b.3. Bytes bought nothing
across the first five because the extra bytes were re-statements. The second
pass spends 50% more bytes than baseline and buys eleven points, so the flat
relationship is a property of what the extra bytes contained, not of the
budget.

It still rules out the same three explanations. The fixed-arity bound is not
the constraint, because 94 sets produced 4 overwrites. The table is not full,
at 122 of 256. And retrieval is not involved, because the whole store goes to
the answering model.

SeCom reports segment-level memory well ahead of session-level on this
benchmark, and that did not reproduce here. Their gain is a retrieval gain,
measured with an embedding retriever selecting among segments; with the whole
store passed there is no selection step for a better segmentation to improve.

### 7b.1a What is missing is the named things

> **Withdrawn.** Its device arms were built from 45% of each conversation; see 7f.

Checking the questions the store could not answer, the missing golds were
"Matt Patterson", "Bach and Mozart", "bowls, cup": a person, two composers, two
objects. Stored in their place were themes, self-care and adoption and
volunteering. The writer is summarising, and summarising is the operation that
drops a proper noun. CogCanvas reports the same failure from a different
direction, "use type hints everywhere" becoming "the user prefers type hints",
and attributes 78.8% of its failures to extraction gaps of this kind.

The check also bounds the ceiling measurement. Of eight unsupported questions
examined by hand, six have none of the gold's content words anywhere in the
store and are correctly judged; two have them and may be false negatives. The
ceiling is roughly right rather than exactly right.

### 7b.2 The answer-length rule is fair, and the arm that said otherwise was not

mem0's answer prompt caps the answer at five or six words. Because this store
is already compressed, the cap looked like it might compress a second time:
"Cherish family" was marked wrong against a gold of "they are important and
mean the world to her". Lifting the cap scored 46.78 against 34.76 across the
first two conversations, which read as a protocol artefact worth twelve points.

It is not one. The gold answers have a median length of three words, and under
the cap the answers also have a median of three. The cap is calibrated to the
target. Without it the answers run to a median of 27 words and a 90th
percentile of 61, so the judge is being shown a paragraph that contains the
gold somewhere inside it rather than an answer:

    gold   magical
    capped Source of joy
    uncap  Gina describes dance as a source of joy and a stress fix. On 202...

Both are wrong about the same fact and only the long one passes. Of the 33
answers the lift turned from wrong to right, one says outright that it does not
know. The gain is recall bought with precision under a judge that accepts
containment, not evidence that the memory served the question better.

So the capped number is the number, and the uncapped arm measures sensitivity
to answer format rather than anything about the store. The earlier reading here
was wrong and the claim that the protocol penalises byte-efficient
representations is withdrawn; it was built on a comparison that changed the
task.

### 7b.3 The prompt allowance costs about four points, and embeddings halve it

An earlier reading of this said the allowance was free. It was measured on a
store whose whole-store arm scored 36.18 in one run and 39.47 in another, so
the comparison it rested on was inside its own noise. Repeated on a store where
the whole-store arm reproduces, it does not hold.

Two runs, one fixed store, only the retrieval differing:

| shown to the answerer | bytes | run 1 | run 2 |
| --- | --- | --- | --- |
| the whole store | 10630 | 40.13 | 40.79 |
| the 30 nearest by embedding | 2422 | 36.84 | 36.84 |
| the 30 best by word overlap | 2437 | 34.87 | 34.87 |
| the 15 nearest by embedding | 1204 | 34.87 | 35.53 |

Both ranked arms reproduce exactly, so the differences are the effects and not
the noise, which runs to 0.66 here.

Selecting at all costs something: 3.6 points with embeddings, 5.6 with word
overlap. The device has to select, because it carries about 2.4 KB of memory in
its prompt and the store is four times that. So the constraint is real and it
is priced, which is what this section was supposed to establish and previously
did not.

What embeddings buy is half that cost back, reproducibly, at the same number of
bytes. The device cannot run the model that produces them; it can call one, as
it already calls a chat model, and keep the vectors locally. At 1536 int8
dimensions a vector is about 1.5 KB, so a few hundred memories fit in PSRAM,
and the dot products are local. The radio cost falls on writes, one small call
per memory, and a query costs nothing. Memory is re-read far more often than it
is written, so that is the right way round.

Whether two points justifies the machinery is a judgement, not a measurement.
What the measurement settles is that the gap to mem0 is not mostly here: even
handing the answering model everything, this store reaches 40.5 on this
conversation.

### 7b.3a The gap pass on the whole dataset, and a change made badly

> **Withdrawn.** Its device arms were built from 45% of each conversation; see 7f.

The gap pass and the undated-event fix went into the same run, so their effects
cannot be separated. That was a mistake, and the numbers below carry it.

Over all 1540 questions the two together score 38.83 against a baseline of
38.90: no net change, from a configuration that scored 43.42 against 34.21 on
the one conversation it was developed on. Single-conversation results have now
misled twice.

The categories say what happened rather than nothing happening:

| category | baseline | gap pass + dates | change |
| --- | --- | --- | --- |
| single-hop (841) | 35.91 | 40.19 | +4.28 |
| multi-hop (282) | 39.36 | 37.59 | -1.77 |
| open-domain (96) | 40.62 | 33.33 | -7.29 |
| temporal (321) | 45.79 | 38.01 | -7.78 |

Single-hop is where the whole remaining gap sat and it is the largest category,
and the gap pass moves it. Temporal falls by about as much, and the mechanism
is an interaction between the two changes: the second pass writes events the
model does not date, and the fix renders an undated event without any date at
all, so the store carries less dated material than before. On conv-26 temporal
ran 64.9 with the dates wrong and 56.8 with them removed, which is the same
story on one conversation.

Removing the stamp stopped the store asserting a date nobody supplied, and also
discarded the ordering it did carry. Labelling it keeps both: an undated event
renders as "(recorded 2026-09-13) ...", which a reader can use for sequence
without reading it as when the event happened.

### 7b.4 The literature's gains are retrieval gains, and this design has no retrieval

Three published results that should have applied here did not, for the same
reason each time.

SeCom reports segment-level memory at 69.33 against session-level at 51.18 on
this benchmark. Reproduced here, topical segmentation scored 45.39 against a
baseline that spans 44.08 to 50.00. Their gain is measured with an embedding
retriever choosing among segments; a better segmentation gives it better units
to choose between. Passing the whole store to the answering model removes the
choosing, and with it the gain.

CogCanvas names reranking as its largest single component, worth 11.5 points,
and says plainly that retrieval precision matters more than the extraction
method. There is no reranking step here to contribute anything.

The budget paper's consolidation operators are aimed at fitting relevant
evidence into a retrieval budget. The slots here are already one fact each,
with little redundancy to merge: 36 subtopics for one speaker covering lgbtq,
career_interest, charity_race, adoption, school_event and so on, few of which
share content.

The pattern is worth stating because it bounds what can be borrowed. A device
that hands its whole store to the model has no retrieval stage, so the part of
the literature that improves retrieval cannot be applied, and the part that
improves extraction is the only part that can. It also explains why coverage
here is insensitive to how facts are segmented or how many are written: those
are retrieval-shaped levers being pulled on a system with nothing to retrieve.

For calibration, CogCanvas scores 32.4 overall on LoCoMo at about 1250 context
tokens per query. Its failure analysis attributes 78.8% of failures to
extraction gaps, 14.9% to temporal blindness and 6.4% to broken reasoning
chains, and gives "use type hints everywhere" becoming "the user prefers type
hints" as its example of what extraction drops. That is the same failure this
store shows when a value is cut at 96 bytes.

## 7c. Profiling the failures, and five hypotheses that did not survive

> **Withdrawn.** The failure profile was taken on stores built from 45% of each conversation; see 7f.

Three hundred failures were labelled by mechanism rather than read by hand:

| mechanism | share |
| --- | --- |
| the store holds it and the answer reports a different stored fact | 36.0% |
| the store does not hold it | 28.3% |
| the store holds it and the answer says it does not know | 10.7% |
| the gold has several parts and the answer gives one | 10.0% |
| the answer is right but less specific | 9.0% |
| the answer's date is wrong | 6.0% |

Dates account for 35% of temporal failures and incompleteness for 32% of
multi-hop ones, so the categories fail for different reasons and a single fix
was never going to move all of them.

### 7c.1 What separates a right answer from a wrong one

> **Withdrawn.** See 7f.

Failures and successes separate on one thing: whether a single stored line
carries the gold's content.

| | failures (926) | correct (575) |
| --- | --- | --- |
| no single line carries it | 55.2% | 21.9% |
| one line carries part | 30.3% | 36.5% |
| one line carries it | 14.5% | 41.6% |

The weaker test, whether the words appear anywhere in the store, says the
opposite: 67.5% of failures have them. They are scattered across facts. This
also explains the gap between what a judge can answer from the whole store,
58%, and what gets answered, 38.8%: the judge assembles across lines and the
answering model, asked for five or six words, does not.

It is a description and not a prescription. Joining each group into one line,
on one fixed store so only the rendering differed, scored 38.49 against 40.13,
and the unjoined arm repeated exactly twice. Making a line carry the answer by
concatenation does not make it answerable. Scattering is a symptom of degraded
extraction rather than the cause of the failure.

### 7c.2 The one robust finding: rules cost extraction

> **Withdrawn.** Nine prompt changes moved nothing because the input was truncated, not because rules cost extraction; see 7f.

Every addition to the extraction prompt reduced what was extracted.

| prompt | result |
| --- | --- |
| terse, one sentence | 110 slots |
| six numbered rules | 83 slots |
| plus keep every named thing | 80 slots, coverage 38.82 against 44-50 |
| plus write self-contained facts | self-contained coverage 31.21 against 38.67 |

Four independent observations, and the last is the one that matters: a rule
written specifically to produce self-contained memories produced fewer of them.
The prompt competes with the conversation for the model's attention, so
improving extraction by writing better instructions is not available in this
architecture. What is left has to be structural.

### 7c.3 Four hypotheses tested and refuted

> **Withdrawn.** See 7f.

Each was measured on one fixed store where possible, so only the thing being
tested differed.

**The extra facts are distractors.** The gap pass raised coverage eleven points
and the score two and a half. Ranking the store down to the 30 best-matching
lines per question recovers nothing: 36.84 at 2365 bytes against 36.18 at
13048. There is nothing to rank away.

**The grouped rendering drops the labels.** It does: 45% of rendered lines lost
the part of their key that distinguishes them, so three bare values sat under
"nate.favorite" with no way to tell the film from the game. Restoring the
labels costs 2.7% more bytes and is worth about one point, against
run-to-run noise of the same size. Kept as a correctness fix, not claimed as an
improvement.

**Values are truncated mid-word.** 16% of values end at the 96-byte cap and 91%
of those break a word. Raising the cap to 160 removes truncation entirely, with
the longest value reaching 122, and scores 34.87 against 40.79. That is the
second time this change has measured worse, so the cap is not binding and 96
stands.

**Memories should be self-contained.** Refuted above, both by the join test and
by the rule that tried to produce them.

### 7c.4 The gap pass, attributed

> **Withdrawn.** See 7f.

Three full runs separate it from the date handling, on the nine conversations
all three completed:

| run | overall | single-hop | temporal |
| --- | --- | --- | --- |
| neither | 37.92 | 35.28 | 43.94 |
| date fix only | 36.98 | 35.15 | 43.25 |
| gap pass and date fix | 37.77 | 38.46 | 38.75 |

The date handling is neutral on score, which leaves the gap pass owning both
the single-hop gain of 3.2 and the temporal loss of 5.2. It trades one category
for another at roughly par and is not an improvement. The date change stays for
correctness: it stopped the store answering "when did this happen" with the day
it was read.

## 7d. The schema costs more than the compression

> **Withdrawn.** The 28-point gap was the truncation. Keyed slots on the whole input reach 66.45 against the notes' 67.76; see 7f.

The bound on all of this was never measured until now. Answering from the whole
conversation, with the same prompt and the same judge, scores 78.95 and 79.61 on
conv-26. So the answering and grading stack is not the limit, and the 40 the
slot store reaches is not close to one either: 39 points are lost when the
conversation becomes memory.

Two things happen in that step and they had always been measured together. The
text is compressed about six times, and it is forced into a 32-byte key with a
96-byte value. Giving the same model the same conversations and the same byte
budget, and letting it write in whatever form it likes:

| representation | bytes | run 1 | run 2 |
| --- | --- | --- | --- |
| free-form notes | 12293 | 67.76 | 69.74 |
| fixed-arity slots | 10630 | 39.47 | 39.47 |

The slot arm reproduces exactly. An earlier version of the note prompt said the
questions would ask "which book, which day, whose dog, how many", which is worth
about three points and has been removed; the table above is without it. The
notes used 16% more bytes, so on bytes alone the gap is nearer 25 than 28, and
it is still the largest effect measured anywhere in this work.

The model is the same in both arms. The device writes its slots with gpt-4o, as
llm_info now reports, and gpt-4o wrote the notes.

So compression is cheap and the schema is expensive. Going from the whole
conversation to 12 KB of prose costs about nine points; going from 12 KB of
prose to 10 KB of slots costs about twenty-eight. The contribution this design
rests on is the part that costs.

### 7d.1 What this does and does not overturn

> **Withdrawn.** See 7f.

It does not overturn bounded memory. LoCoMo runs 19 to 32 sessions and fills
122 of 256 slots, so nothing here exercises eviction, supersession, flash wear
or the prompt budget under real pressure. Free-form notes grow at about 560
bytes a session with no ceiling, no update semantics and no handle to rank by,
and the benchmark cannot see any of that.

What it overturns is the unit. The key-and-value template is what costs, not
the boundedness. A store of bounded, dated, evictable free-form lines keeps
every device property argued for in sections 2 to 5 and drops the part that
measured badly. Supersession would move from same-key replacement to
similarity, which is what the embedding vectors in 7b.3 would be for.

The honest form of the claim is no longer "fixed-arity slots are how a device
should hold memory". It is that memory priced by the byte should compress how
much it keeps, not the shape of each thing it keeps, and that forcing facts
into a template costs far more than the bytes the template saves.

## 7e. The regime the benchmark cannot see, and what survives it

Everything in 7d was measured where the whole store fits in what the answering
model is given. Every argument in sections 2 to 5 is about what happens when it
does not. Stacking five conversations' notes into one store, 81 KB against a
2.4 KB allowance, reaches that regime, and the conversations stacked in are what
the same device would have accumulated rather than distractors invented for the
test.

| what the answerer is shown | bytes | score |
| --- | --- | --- |
| notes, most recent | 2400 | 0.66 |
| notes, ranked by embedding | 2358 | 53.95 |
| slots, ranked by word overlap | 2346 | 34.87 |
| notes, this conversation only | 12293 | 67.76 |
| notes, the whole store | 81248 | 65.13 |

The first three are the same allowance and differ only in what fills it.

An append-only note file under a recency window scores 0.66. Not degraded,
gone: at 34 times the budget the window holds the tail of the most recent
conversation and nothing about the one being asked. This is the first
measurement in this work where bounded, ranked storage demonstrates the thing
it was built for, and it is the answer to "why not simply keep notes".

The free-form unit still wins by 19 points at the same budget, so the schema
result of 7d holds here too and is not an artefact of everything fitting.

What makes free-form usable under a budget is the ranking, and it has to be
semantic. Free text has no key to rank on. Section 7b.3 measured embeddings as
worth two points over word overlap when the store fits, and judged that a thin
case for the machinery. In this regime it is not thin: it is what the design
depends on.

Distraction is mild. Five times more content costs 2.6 points, 67.76 against
65.13, while ranking down to the allowance costs 13.8. Selecting hurts more
than accumulating.

### 7e.0 The key is not what misfiles facts; it is what stops them being misfiled

> **Withdrawn.** Both attribution figures were measured on stores built from different amounts of input; see 7f.

A key is person.topic, so writing one requires deciding whose fact it is before
anything depends on the answer. Checked against the source across six
conversations, 10.4% of keyed facts are filed under the wrong person, and the
reading here was that a sentence carries its own subject and avoids the
decision. That reading was wrong, and the keyless store built on it says so.

Measured on conv-26, the same conversation and the same model throughout:

| store | facts | speech acts | wrong person | score |
| --- | --- | --- | --- | --- |
| offline notes | 215 | 3% | 7% | 67.76 |
| keyed slots | 88 | 2% | 12% | 40.79 |
| keyless, no recall in prompt | 73 | - | 17% | 37.50 |
| keyless, event framing | 127 | 14% | 15% | 36.84 |
| keyless, reader framing | 143 | 7% | 27% | 34.21 |

Attribution error and score move against each other across every arm, and
nothing else measured this session does: not the number of facts, not bytes,
not the share carrying a name or number, not the share a single line can
answer. Two of those were tried as levers and moved nothing.

So the key is the mitigation rather than the fault. Made to choose a person
explicitly for every fact, the model chooses better than it does naming people
in passing inside prose. The keyless store was built to remove a decision that
turns out to be worth making.

What remains true is that the offline notes misattribute half as often as the
best device arm, 7% against 12%, and score 27 points higher. The device's
disadvantage is real and it is concentrated here, but it is not the key that
causes it.

### 7e.1 What the design should be

| memory | score at 2.4 KB |
| --- | --- |
| append-only, recency window | 0.66 |
| fixed-arity slots, word overlap | 34.87 |
| bounded free-form lines, embedding rank | 53.95 |
| unbounded, everything shown | 65.13 |

Keep the harness and change the unit. Bounded count with eviction, budget
rendering, dates, atomic flush and buffered writes all survive 7d and are
vindicated by the 0.66. The key-and-value template does not. Supersession moves
from same-key replacement to similarity, which is the same vector the ranking
needs, so one embedding per memory serves both.

The cost is a small call per memory written and none per query, which is the
right way round for something re-read far more often than written. 1492 lines
at 1536 int8 dimensions is about 2.2 MB, inside the 8 MB of PSRAM, and the dot
products are local.

## 7f. The device had been reading 45% of every conversation

Long messages reach the device as a series of chat_buf calls. The sender
escaped backslashes and quotes and not newlines, and a real newline inside a
quoted console argument ends the command, so every chunk was cut at its first
one. A 3140-byte conversation arrived as 1426. Escaping newlines as \n did not
help: the console tokenizer consumes backslash escapes before the command sees
them and the byte went missing instead, one per line. Chunks are base64 now.

Nothing could tell the sender what arrived, which is why it survived every
measurement here. chat_buf reports an FNV hash of what it holds and the sender
checks it, raising rather than proceeding.

On conv-26, with the same firmware, the same prompts and the same store:

| | facts | score |
| --- | --- | --- |
| keyed slots, 45% of the input | 84 | 40.79 |
| keyed slots, all of the input | 118 | 66.45 |
| offline notes, all of the input | 215 | 67.76 |

The device is now within 1.3 points of an offline call with no device in it.

### 7f.1 What this invalidates

Everything in 7c, 7d, 7e and 7e.0 compared a device reading half a conversation
against an offline call reading all of it. The conclusions drawn from that
comparison do not stand:

- **"The schema costs more than the compression", 7d.** The 28-point gap between
  fixed-arity slots and free-form notes was the truncation. Keyed slots on the
  whole input reach 66.45 against the notes' 67.76.
- **"The key is the mitigation for misattribution", 7e.0, and the claim it
  replaced.** Both attribution figures, 12% and 7%, were measured on stores
  built from different amounts of input.
- **The keyless L5 work.** Six configurations were tuned against a baseline
  that was broken in a way none of them addressed.
- **"Rules cost extraction", 7c.2.** Nine prompt changes moved nothing, which
  is what a truncated input predicts whatever the prompt says.

What survives is what was measured offline on fixed stores: the ranking
experiments in 7b.3, the growth-regime result in 7e, and the full-context bound
of 79.3. Those never involved the device path.

### 7f.2 Every extraction call is now on the record

The run above is the first with a per-call trace: bytes delivered and verified,
prompt size, seconds, facts stored, and the store's own counters, one line per
call in ondevice.jsonl. For conv-26: 19 calls, none failed, 88638 bytes
delivered, 4 to 9 facts a call and 118 in total, prompts from 6835 to 9949
bytes, a median call of 17.3 seconds.

A harness that cannot say what it sent and what came back will hide a fault
like this indefinitely, and did. llm_info, tools_dump, the uptime line and this
trace are all the same repair.

## 7g. The whole dataset, read whole

With the transfer fixed, all 1540 questions across ten conversations:

| method | single | multi | open | temporal | overall |
| --- | --- | --- | --- | --- | --- |
| **MimiClaw, on the device** | **59.81** | **61.35** | 43.75 | **64.17** | **60.00** |
| Mem0 | 67.13 | 51.15 | 72.93 | 55.51 | 62.14 |
| Zep | 61.70 | 41.35 | 76.60 | 49.31 | 56.32 |
| LangMem | 62.23 | 47.92 | 71.12 | 23.43 | 52.08 |
| OpenAI Memory | 63.79 | 42.92 | 62.29 | 21.71 | 51.10 |
| A-Mem | 39.79 | 18.85 | 54.05 | 49.91 | 38.95 |

Truncated, the same configuration scored 38.90. Every one of the ten
conversations improved, by 2.2 points on the smallest and 34.0 on the largest.

The device is 2.1 points behind mem0 overall while carrying 2.4 KB of memory in
its prompt, with no vector index and a 96-byte limit a fact.

Two categories lead the table. Multi-hop at 61.35 is 10.2 ahead of mem0 and
20.0 ahead of Zep; temporal at 64.17 is 8.7 ahead of mem0 and 42.5 ahead of
OpenAI's memory product. Those are the two mechanisms this design spent itself
on: grouped rendering puts one storyline's facts together, and the event log
carries the day a thing happened rather than the day it was read. Open domain
at 43.75 is the one clear deficit, against Zep's 76.60, and it asks for
associative general knowledge that fixed-arity slots do not hold.

### 7g.1 What the device did, for all 274 calls

| conversation | calls | delivered | facts | median s | prompt B | errors |
| --- | --- | --- | --- | --- | --- | --- |
| conv-26 | 21 | 95836 | 137 | 19.1 | 9935 | 0 |
| conv-30 | 19 | 72378 | 82 | 20.3 | 9943 | 2 |
| conv-41 | 32 | 139211 | 128 | 18.6 | 9938 | 2 |
| conv-42 | 29 | 117288 | 131 | 17.7 | 9941 | 2 |
| conv-43 | 29 | 131093 | 119 | 22.1 | 9945 | 2 |
| conv-44 | 28 | 125357 | 157 | 20.5 | 9945 | 0 |
| conv-47 | 31 | 129264 | 178 | 18.1 | 9938 | 2 |
| conv-48 | 30 | 121668 | 226 | 17.8 | 9940 | 1 |
| conv-49 | 25 | 100542 | 144 | 15.1 | 9924 | 1 |
| conv-50 | 30 | 127108 | 116 | 19.5 | 9942 | 4 |

1,159,745 bytes delivered and checksum-verified, 1355 facts stored, a median
call of 18.9 seconds and 87 minutes of model time.

Of the 16 errors, 14 are timeouts and 12 of those stored facts anyway, 63
between them: the write landed and only the reply was late. Without the trace
they would read as conversations that inexplicably scored badly. The two
ChatTruncated are single chunks corrupted on the wire, which the checksum
caught and which are now retried.

The prompt sits at 9,924 to 9,945 bytes on every conversation past its early
sessions, which is the render budget saturating. Past that point what reaches
the model is decided by the ranking, and the growth experiment puts word
overlap at 49.34 against 64.47 for embeddings at the same allowance. That is
where the next gain is, and it is the one mechanism measured as worth building
and not yet built.

## 7h. What the slot scheme buys besides accuracy

All of this is from the traced regression, not from the design's intentions.

### 7h.1 The budget is spent by relevance, not by recency

This is most of the 46 points over the markdown baseline, and it is not the
distinction the early version of this document claimed. Both are bounded: the
markdown baseline reads the last 2 KB of MEMORY.md and the slot store renders
at most 2 KB, so "slots are bounded, markdown is not" was wrong and mem_scale
showed it. What differs is how the same budget is spent. Markdown keeps the
most recent bytes, so an early fact scrolls out and is gone; slots spend the
budget on what the current question makes relevant.

The growth experiment is the clean statement of it: an append-only note file
under a recency window scores 0.66 at 34 times the budget. Not degraded, gone.

### 7h.2 A fact is corrected in place

Of 1062 writes across ten conversations, 225 landed on a key that already
existed and replaced it. A free-form store keeps both versions and leaves the
reader to date them. Same-key replacement is what "single" becoming "married"
costs here: one write, no contradiction left behind.

### 7h.3 Flash wear

1062 writes produced 148 flash writes across ten conversations, a write
amplification of 0.14. SPIFFS has a finite write life and it is a real
consumable on this device; appending to a markdown file rewrites it each time.

### 7h.4 Retrieval costs no radio

Ranking is a lexical score computed on the device. A question sends nothing.
mem0 and Zep query a vector store per question. This is the design premise of
section 2 actually paid off: memory is a recurring radio cost, and the cheapest
retrieval is the one that never leaves the chip.

### 7h.5 The number worth quoting is accuracy per byte

The store holds 205 KB for 755 KB of conversation, which is 4x and is not
interesting on its own. What is interesting is what reaches the model: the
device carries about 2.4 KB of memory in its prompt and scores 60.00, while
mem0 returns up to 7000 tokens of retrieved memory per question, roughly 28 KB,
and scores 62.14.

About a tenth of the bytes for 96.6% of the score. That is the claim section 2
set out to make and the first version of it that rests on a measurement.

## 7i. LongMemEval, and what it measures that LoCoMo cannot

LoCoMo asks four kinds of question and none of them is whether a corrected fact
stays corrected. Same-key replacement is the mechanism this design is built
around, 225 of 1062 writes in the full regression landed on a key that already
held something, and nothing had ever tested whether that produced a right
answer. LongMemEval has knowledge-update as a category of its own.

Oracle split, 60 questions, ten of each type:

| category | score |
| --- | --- |
| single-session-preference | 90.00 |
| single-session-user | 90.00 |
| temporal-reasoning | 80.00 |
| single-session-assistant | 70.00 |
| knowledge-update | 60.00 |
| multi-session | 60.00 |

75.00 overall, on 91 ingest calls with no errors and 452 facts stored.

Temporal at 80 is consistent with LoCoMo, where it is also the strongest
category. Knowledge-update at 60 is the finding, because it is the mechanism
the design rests on and this is the first measurement of it.

### 7i.1 Same-key replacement does not fire, because the key is never the same

The failures answer with the superseded value: the sneakers are under the bed
when they have been moved to a shoe rack, the vehicle is a Mustang when it is
now an F-150. Reproducing one and reading the keys shows why:

    user.sneaker_storage       2023-11-30 plans to store old sneakers in a shoe rack
    user.sneaker_care          2023-08-11 plans to polish old sneakers at the cobbler
    user.closet_organization   2023-11-30 plans to organize the closet, storing old sneakers

Three facts about the same shoes under three keys, none of them replacing
another. Replacement needs the writer to choose the same key for the same
subject across sessions, and the key is invented fresh each time. A different
session and a different phrasing produce a different key, so the old value sits
beside the new one and the answer picks whichever the ranking surfaced.

This is the same failure as the misattribution in 7e.0 and it has the same
cause: the format asks the model for a commitment it has no way to make
consistently. There the commitment was whose fact it is; here it is which fact
this is a new version of.

It is also a double failure. The gold for that question is the *initial*
location and the store has neither value as a location: all three entries record
a plan rather than a state, so the question could not be answered from the store
whichever key had won.

Supersession by similarity rather than by key is what the embedding vectors in
the retrieval note would give, and this is now the concrete argument for it: it
is not only a better ranking, it is the only way this design's update semantics
can fire at all.

## 8. Honest risks

1. **A fixed schema may not fit an open personal-agent domain.** Mitigated by
   a `misc.*` overflow region; the fraction of facts landing there is itself
   a finding, and if it is high the design is wrong.
2. **Extraction quality is the model's, not the harness's.** By Chapter 3's
   separation rule these must be measured on different axes; a bad slot
   value is not a rendering failure.
3. **Lexical overlap is a weak relevance signal** and embeddings do not fit
   on the device. It may be sufficient, or it may be the dominant failure
   source. This is the thing to measure, not to assume.
4. **128 slots is a guess.** The sweep should include it.
