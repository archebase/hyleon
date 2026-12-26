# Security report

If you find an authentication bypass, unauthorized read or write, remote code execution, credential
leak or cross-tenant data exposure, report it through GitHub's private vulnerability reporting: open
the repository's Security tab and select "Report a vulnerability". Do not paste vulnerability
details into a public issue, pull request, discussion or chat. If private reporting is unavailable,
contact a maintainer through a private channel they provide.

Include the affected version or commit, deployment method, reproduction steps, impact and redacted
logs. You may identify credential types and configuration key names, but do not include passwords,
tokens, kubeconfigs, complete DSNs or signed URLs. Reproduce with isolated local data whenever
possible; do not read other users' production data to prove an issue.

The `trust` authentication and unsigned test database in the local regression template rely on
loopback and an isolated environment. Misuse of the template in a shared service, or an exposed
unauthenticated endpoint, is still a reportable issue; do not dismiss the risk merely because the
configuration option exists.

After verification, maintainers record the owner, affected versions, fix and verification plan in a
GitHub Security Advisory. Do not publish exploit details before the fix is merged. The owner of the
affected system must revoke or rotate leaked credentials; deleting a log line is not a substitute
for rotation.
Use the [regular communication channels](COMMUNICATION.md) for ordinary build failures and feature
issues.
