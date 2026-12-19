# Contributing Guide

Please refer to the detailed [Contribution Guide] in the [WasmEdge/docs] repo.

[Contribution Guide]: https://github.com/WasmEdge/docs/blob/main/docs/contribute/contribute.md
[WasmEdge/docs]: https://github.com/WasmEdge/docs

## Issues

Open issues from the [issue templates]. Every issue must carry the labels of its template.

GitHub adds those labels when the web form is submitted.
Contributors without push access to this repository must use the web forms, not the API or the GitHub CLI.
GitHub [silently drops labels] set through the API by users without push access.
Contributors with push access may use the API or the GitHub CLI, but must fill in the template fields and set its labels.

Issue forms include `s-triage`.
The [Flag unlabeled issues] workflow checks every newly opened issue.
If it has no label, the workflow comments with the issue template requirements and closes it, regardless of the author.

[issue templates]: https://github.com/WasmEdge/WasmEdge/issues/new/choose
[silently drops labels]: https://docs.github.com/en/rest/issues/issues#create-an-issue
[Flag unlabeled issues]: ../.github/workflows/flag-unlabeled-issues.yml

## Coding Style

You must follow these coding style guidelines:

- C++17 standard
- Follow LLVM coding style (enforced via `.clang-format` and `.clang-tidy`)
  - 2-space indentation, no tabs; UTF-8 encoding; LF line endings
  - CamelCase for classes, functions, variables, and parameters
- All files must end with a newline and have no trailing whitespace. Run `lineguard` to check
- Do not add inline comments explaining the change

## Commit Messages

In short, all commit messages should follow these standards:

0. [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/)
0. [Developer Certificate of Origin (DCO)](https://probot.github.io/apps/dco/)

You can sign off your commit with Git's `-s` option or by appending the sign-off text to your commit message.
The sign-off must match the Git user and email associated with the commit.

A valid commit should look like this:

```
<type>: <short description of the change>

<optional detailed description>

Signed-off-by: Your Name <your.email@example.com>
```

See [@commitlint/@config-conventional] for allowed `<type>` values.

[@commitlint/@config-conventional]: https://github.com/conventional-changelog/commitlint/tree/master/%40commitlint/config-conventional

### Example

```
docs: update Contribution Guide

Signed-off-by: Alice Chen <alice.chen@example.com>
```

## AI Assistance

WasmEdge allows contributors to use AI tools for assistance. However, the following practices are prohibited:

- Using AI tools to generate code without human review and understanding.
- Using automated AI agents to submit commits or pull requests without human oversight.

## CI Checks

The CI workflows will be approved to run only if:

1. The DCO check passes.
2. Commit messages follow the Conventional Commits standard.
3. The pull request title follows the Conventional Commits standard.
4. The local tests have been run, and evidence (a screenshot or logs) is provided in the PR description.

For which workflows run for a given change and what to do when one fails, see the
[CI Workflows reference](../.github/workflows/README.md).
