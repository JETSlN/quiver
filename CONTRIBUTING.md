# Contributing to Quiver

Feedback from Windows users is welcome. You can help by reproducing a stalled
download, trying the keyboard controls or adding a local test case.

## Report a problem

Search [existing issues](https://github.com/Woodenbowl000/quiver/issues) first.
Include the Quiver version, Windows version, desktop or CLI, steps to reproduce,
what you expected and what happened. For transfer problems, include the file
size and whether you paused, lost a connection or restarted Quiver.

Use a public test file or the local server. Remove cookies, authorization
headers, signed URLs, local usernames and private filenames from reports,
screenshots and logs. Keep sensitive security details out of public issues.

## Build and test

Fork the repository and create a branch for one change. Follow the
[build instructions](README.md#build). From Git Bash at the project root, run

```bash
bash build.sh
python tests/bench.py build/scratch --quick
```

Use a dedicated scratch folder. The benchmark clears its `out` directory,
serves generated files on loopback port 8766 and compares SHA-256 hashes.
Check that the final line reports zero hash failures. For a performance change,
describe the server settings and include before and after results on the same PC.

For desktop changes, check both themes and keyboard navigation. To isolate
the app's download history, close other Quiver windows and launch it with
`QV_HOME="$(cygpath -w "$PWD/build/test-home")" ./build/quiver.exe`.
This setting changes where history is stored. Downloads still go to the
Windows Downloads folder by default.

## Open a pull request

Explain the problem, how your change addresses it and which checks you ran.
Link the issue if one exists. Include a screenshot for visible UI changes.
Keep generated files, local history and downloaded test data out of the commit.
