# Design: {{Title}}

<!--
Template: design document
Usage: copy this file, delete every comment, and replace every {{placeholder}}.
Naming: an English Title Case noun phrase; do not start with a verb or a question. Number level-one headings 1. and level-two headings 1.1.
Three hard rules:
1. Write Summary first so a reviewer can decide whether to keep reading after section 1 alone.
2. Every design choice states its trade-offs, alternatives, and failure modes.
3. Every unresolved question has an owner and a deadline.
-->

| Field | Value |
|---|---|
| Document ID | DSGN-{{YYYYMMDD}}-{{NN}} |
| Version / Status | v0.1 / Draft |
| Author | {{Name, role}} |
| Reviewers | {{Name, role}} |
| Date | {{YYYY-MM-DD}} |
| Related Documents | {{Requirements, research report, specification, test plan}} |

## 1. Summary

<!--
Write: one paragraph stating the proposal, what problem it solves, what the design is, who it affects, and what decision is needed.
Omit: background, implementation details, and alternatives.
Length: 200 words or fewer.
-->

{{Proposal summary.}}

## 2. Background

<!--
Write: the problem, goals, non-goals, and use cases.
Focus on why this is needed now and what is explicitly out of scope.
Omit: industry trends and textbook background.
Length: 300 words or fewer.
-->

### 2.1 Problem

<!-- Write the current problem, its impact, and why existing solutions are insufficient. -->

{{Problem description.}}

### 2.2 Goals

<!-- Write verifiable goals; each should map to a later design section or evaluation. -->

1. {{Goal 1.}}

### 2.3 Non-Goals

<!-- Write items that look reasonable but are explicitly out of scope for this design to prevent scope creep. -->

- {{Non-goal 1.}}

### 2.4 Use Cases

<!-- Write the main use cases and user roles. For each, state the input, action, and expected result. -->

| Use Case | Actor | Input | Expected Result |
|---|---|---|---|
| {{}} | {{}} | {{}} | {{}} |

## 3. Detailed Design

<!--
Write: architecture, APIs, data model, key flows, failure modes, security and privacy, and observability.
Requirement: a reviewer must be able to implement from this section without asking the author.
Omit: full code listings and implementation details unrelated to the design.
-->

### 3.1 Architecture

<!-- Write components, responsibilities, dependencies, and data flows. For a complex system, include an architecture diagram or a textual topology. -->

{{Architecture description.}}

### 3.2 APIs

<!-- Write interface signatures, requests and responses, error codes, and versioning and compatibility strategy. -->

{{API definition.}}

### 3.3 Data Model

<!-- Write data structures, storage choices, indexes, lifecycle, and migration strategy. -->

{{Data model.}}

### 3.4 Key Flows

<!-- Write the happy path and error path of each key flow. Include pseudocode or a sequence description. -->

{{Key flows.}}

### 3.5 Failure Modes and Degradation

<!-- Write possible failure points, detection, degradation strategy, and recovery. -->

| Failure Mode | Detection | Degradation | Recovery |
|---|---|---|---|
| {{}} | {{}} | {{}} | {{}} |

### 3.6 Security and Privacy

<!-- Write authentication, authorization, data classification, encryption, auditing, and privacy impact. If there is no risk, write "None" and explain why. -->

{{Security and privacy design.}}

### 3.7 Observability

<!-- Write logs, metrics, traces, and alerts. State what question each item answers. -->

{{Observability design.}}

## 4. Alternative Designs Considered

<!--
Write: two to three alternative designs; for each, give the approach, pros, cons, and why it was not selected.
Omit: lists without comparison.
-->

| Option | Approach | Pros | Cons | Why Not Selected |
|---|---|---|---|---|
| {{Option A}} | {{}} | {{}} | {{}} | {{}} |

## 5. Unresolved Questions

<!--
Write: open questions, their impact, owner, and deadline.
Omit: questions already decided or TODOs without an owner.
-->

| ID | Question | Impact | Owner | Deadline |
|---|---|---|---|---|
| Q-01 | {{}} | {{}} | {{}} | {{YYYY-MM-DD}} |
