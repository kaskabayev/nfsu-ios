# Savegame paths on a POSIX host

The file calls a title's save code makes through `xbox_NtCreateFile`,
`xbox_NtSetInformationFile` and `xbox_NtClose`, on a temporary directory.
No game files and no guest memory are needed.

```
cmake -S tests/kernel_savegame_posix -B build/savegame-posix
cmake --build build/savegame-posix
ctest --test-dir build/savegame-posix --output-on-failure
```

`tests/kernel_object_paths` is the Windows counterpart for the relative open.
This project builds only on POSIX.

## What it guarantees

Each check is a step `XDeleteSaveGame` or `XCreateSaveGame` takes.

- A directory create returns STATUS_OBJECT_NAME_COLLISION when the directory
  exists. A title uses that answer to tell "slot taken" from a real failure.
  `FILE_OPEN_IF` on the same directory still succeeds.
- An open with `ObjectAttributes->RootDirectory` set to a directory handle
  opens the child by its relative name, with `\` or `/` as separator. A
  relative directory create lands inside the root.
- Setting the delete disposition on an empty directory handle removes it.
- Setting it on a directory that still has files in it reports
  STATUS_DIRECTORY_NOT_EMPTY, in the return value and in the IO_STATUS_BLOCK,
  and leaves the directory and its files. The bridge forwards both to the
  guest. A failure for any other reason, such as the directory being gone
  already, stays STATUS_SUCCESS.
