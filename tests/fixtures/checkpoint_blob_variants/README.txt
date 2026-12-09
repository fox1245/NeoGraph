# Checkpoint store fixtures

`linear_history.sqlite` is a database written by `SqliteCheckpointStore` before a checkpoint could
hold a second value at an occupied (thread, channel, version). It holds the thread `lin` of
`linear_history()` in `tests/test_checkpoint_blob_variants.cpp`: four checkpoints that each continue
the one before, eight channel values, and the first schema string
(`neograph.checkpoint-state-shape/v1`) in every row.

The tests copy it to a temporary directory and open the copy (opening a database runs the schema
statements, so the file is never opened in place). They check that:

- a store of the current tree reads every checkpoint of the file as it was saved;
- saving the same checkpoints into a new database writes the same rows, column for column, except
  for the clock: the shape, `channel_versions`, the save order and the channel values are
  identical to the ones in this file.

To make the file again, build a tree from before that change and run the generator, which is a
disabled test:

    NEOGRAPH_FIXTURE_OUT=$PWD/tests/fixtures/checkpoint_blob_variants/linear_history.sqlite \
      neograph_checkpoint_blob_variants_tests \
      --gtest_also_run_disabled_tests --gtest_filter='*DISABLED_WriteLinearHistoryFixture*'

It writes one file (the journal is merged into it) and prints the dump the tests compare with. With
`NEOGRAPH_TEST_POSTGRES_URL` set it also prints the dump of the PostgreSQL store, which is the string
`kLinearHistoryPostgresDump` in the test. Run on a later tree, the generator makes the same rows
(the same dump) and a file that differs only in the bytes SQLite chooses for its pages.
