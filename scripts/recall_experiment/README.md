# Recall experiment

Use a full copy of the diary vault with `pages`, `digests`, and `.kuni/embeddings`. The experiment loads the whole copy and never edits its notes. The Python runner requires NumPy and uses the `general.llm_diary` and `general.embedding` models from a TOML file. Both endpoints must be local or on a private IP address. The runner uses synthetic conversations and experiment-specific prompts to probe recall behavior against the copied diary.

For a comparison with production, replay the full logged API request as the control. Preserve the system prompt, the complete message history and roles, tool calls and results, tool definitions, model and generation settings. In the treatment, change only the part under test, such as inserting one memory fragment into the original user message. Capture requested actions without executing them. Keep the replay inputs and responses outside Git. Interpret this runner's results within its synthetic setup.

```sh
python3 scripts/recall_experiment/run.py \
  --vault /path/to/copy/data/diary --config /path/to/lab/config.toml \
  --arm prompt loop --output /path/to/lab/recall-results.json
```

`prompt` encourages the model to form one query about its own experience. `loop` lets it formulate an initial query, see the retrieved passages, and ask one follow-up question using a name from a result. The follow-up can check a project's latest status with dated sources. The model can also reply directly. Results record search queries, source IDs, visible replies and model-call durations. Those durations exclude search time. Keep results and the copied diary outside Git.

To include the selections made by the C++ injection path on these synthetic utterances, export the inputs:

```sh
python3 scripts/recall_experiment/run.py --print-cases > /path/to/lab/messages.json
```

Run the opt-in `SearchAllRealRun.RecallExperimentBaseline` test from the lab working directory, with `KUNI_RECALL_SNAPSHOT` set to the copied vault and `KUNI_RECALL_MESSAGES` set to the utterance file. Use the local embedding endpoint in that directory's `config.toml`. An optional local `working_memory.md` supplies the working-memory shortlist. The fixture writes `native_cards.json` in that directory.

```sh
KUNI_RECALL_SNAPSHOT=/path/to/copy/data/diary \
KUNI_RECALL_MESSAGES=/path/to/lab/messages.json \
  /path/to/build/bin/Tests --gtest_filter=SearchAllRealRun.RecallExperimentBaseline
```

Pass `--native-cards /path/to/lab/native_cards.json --arm native prompt loop` to compare all three paths on the same inputs. Use `--as-of YYYY-MM-DD` for a repeatable freshness window. The runner is an experiment script and has no runtime entry point in Kuni.
