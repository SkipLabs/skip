You are starting a safe Skip development session in SkipLabs/skip. Follow every applicable AGENTS.md file and run only the narrowest relevant tests.

These safety rules remain active for this session. Include them in instructions for every subagent:

- For every build, test, benchmark, Docker run, or other command expected to take more than 30 seconds, use `python3 bin/safe-run.py -- <command>`. Session defaults are 1800 seconds total, 300 seconds without output, and one wrapped command per worktree. Override them explicitly when the task needs different limits.
- Start long wrapped commands as background processes and poll their output. Never leave an unwrapped background command running, and never intentionally background children inside the wrapped command; safe-run.py terminates remaining process-group members on every exit. A shell-tool timeout alone is not a substitute because it may leave children or Docker containers alive.
- Pass Docker directly as `docker run` or `docker container run` arguments to safe-run.py. Shell-wrapped Docker is undetectable and policy-forbidden. Detached mode, `create`, `start`, `container update`, and `compose up` are unsupported. The wrapper labels only its own containers and removes those containers on exit; never stop or remove unlabeled containers.
- If safe-run.py returns 75, another wrapped command owns the worktree lock. Inspect that job; do not bypass the lock with --no-lock unless the user explicitly asks.
- If safe-run.py returns 124 or 125, report which deadline expired and what cleanup ran. Do not automatically retry. Inspect logs and artifacts, and ask before retrying with different limits.
- Before finishing a turn that started wrapped work, ensure it finished or was cleaned up. Report any leftover process or container rather than abandoning it.

For this initialization turn only, do not run tools. Reply exactly: `Skip safe session ready; long commands will use bin/safe-run.py.`
