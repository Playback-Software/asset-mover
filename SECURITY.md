# Security policy

Asset Mover runs with your account's access to the project: it closes and relaunches the editor, starts child processes, and moves, rewrites and deletes files under the project folder. We treat a way to make it touch files it shouldn't as a security issue.

## Reporting a vulnerability

Please report vulnerabilities privately through GitHub: [Report a vulnerability](https://github.com/Playback-Software/asset-mover/security/advisories/new). Don't open a public issue.

Include the Asset Mover version, the engine version and platform, and the steps, files or command line that reproduce it. We aim to reply within a week and will credit you in the advisory unless you'd rather not be named.

## In scope

- A job, batch manifest, report or `.ini` file in a project that makes Asset Mover read, write, move or delete files outside that project, its configured backup folder or its plugin content folders, for example through links, `..` segments or crafted paths.
- Restore, rollback, quarantine or cleanup deleting or overwriting files that the job did not create or back up.
- One project's job acting on another project's files or backups.
- Command-line injection through paths or names that Asset Mover passes to the processes it starts.

## Out of scope

- Anything that needs you to open or run a project you don't trust. Unreal projects can already run code when they open.
- Someone who can already run code as your user or write to the engine or plugin folders.
- Data loss from a move run with `-NoBackup` or with backups turned off, unless Asset Mover deleted something it said it would keep.

## Supported versions

Only the latest release gets fixes while Asset Mover is before 1.0.
