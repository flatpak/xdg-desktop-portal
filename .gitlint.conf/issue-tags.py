# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors

import re

from gitlint.rules import CommitRule, RuleViolation

TAG_RE = re.compile(r"^(Closes|Fixes|Resolves)\s*:\s*(.*)$", re.IGNORECASE)
TAG_WORD_RE = re.compile(r"^(Closes|Fixes|Resolves)\b", re.IGNORECASE)
# Anything that looks like an issue or commit reference
REFERENCE_RE = re.compile(r"(#\d+|https?://\S+|[0-9a-f]{7,40}\s*\()", re.IGNORECASE)
URL_RE = re.compile(r"^https?://\S+$")
# Kernel style: Fixes: 03882d2f9cd9 ("the original commit subject")
FIXES_COMMIT_RE = re.compile(r'^[0-9a-f]{7,40} \(".+"\)$')

FORMAT_MSG = "Use 'Closes: $URL' for issues and 'Fixes: sha (\"subject\")' for commits"


class IssueTags(CommitRule):
    """Require full issue URLs and kernel-style Fixes tags.

    GitHub's "#N" shorthand is invisible outside of GitHub, so issue
    references must use a tag with a full URL. Fixes tags must
    reference a commit so that stable branches can pick them up.
    Other tags are not checked.
    """

    name = "issue-tags"
    id = "UC3"

    def validate(self, commit):
        violations = []

        # The body starts at line 2, after the title
        for i, line in enumerate(commit.message.body, start=2):
            match = TAG_RE.match(line)
            if match:
                tag, value = match.groups()

                if tag.lower() == "fixes":
                    if not FIXES_COMMIT_RE.match(value):
                        violations.append(
                            RuleViolation(self.id, FORMAT_MSG, line, line_nr=i)
                        )
                elif not URL_RE.match(value):
                    violations.append(
                        RuleViolation(
                            self.id,
                            "Use a full URL, e.g. "
                            "'Closes: https://github.com/flatpak/xdg-desktop-portal/issues/N'",
                            line,
                            line_nr=i,
                        )
                    )
                continue

            # Tag word without the colon, e.g. "Closes #123,
            # closes flatpak/xdg-desktop-portal#124" or
            # "Fixes deadbeef (\"subject\")"
            if TAG_WORD_RE.match(line) and REFERENCE_RE.search(line):
                violations.append(RuleViolation(self.id, FORMAT_MSG, line, line_nr=i))

        return violations
