# A cooked package is staged, then renamed into place

Status: accepted

## Context

A cook unpacks build dependencies into a sysroot, runs the build script, stages the result, works out the package's runtime dependencies and packages it with pkgar; `repo_builder` then publishes the packages into `repo/<target>/`. A cook can be interrupted at any point, and `clean_target` deletes most of what a cook leaves behind.

## Decision

### Atomic directories

The sysroot is built in `sysroot.tmp` and the stage in `stage.tmp`, and each is renamed into place only when complete, so a directory with the final name is always whole.

### Dependency caches

- Both the sysroot cache and the stage cache are invalid without their init tag; `build` rebuilds them when the tag is missing.
- When `clean_target` is on, a tag file keeps the dependency directory from being removed until the build has used it; `clean_deps_dir` removes the tag after the build. The tags themselves are kept for the next check.
- `build_deps_dir` returns a signature key even for an empty dependency list; the key is not read in that case.
- A recipe that a cook needs but does not name counts as a dependency, unless the command has `--with-package-deps`. A dependency whose source lives in this repository (`[source] path`, no `[source]`, or a `same_as` that ends at one of these) is checked like a named recipe: its source and its build dependencies. Any other dependency (`git`, `tar`, remote) keeps its cached package, also when its patches, its `recipe.toml` or the packages it was built against changed. So name such a recipe when it has to follow a change: `make r.drivers,initfs` after a change in `components/base`.
- The check compares file times. A source file with a time in the future makes every cook build again until that time has passed, and a changed file with a time older than the package is not noticed.
- Only the named recipes and their package dependencies are published into `repo/`. After `make r.initfs` a rebuilt `base` is inside the new `initfs`, while `repo/` still holds the old `base` package; `make rebuild` publishes everything.

### The build folder between cooks

- The build folder is kept only when the last cook succeeded and the inputs listed below are still the same. `build_inputs.blake3` beside the folder holds a digest of those inputs. `build` deletes the file before it uses the folder and writes it again, as a new file that is then renamed, once the stage is complete. Without the file, or with another digest, the folder is emptied; so a cook that failed or was killed is followed by one that starts from an empty folder.
- The digest covers inputs whose change a build tool does not notice by itself: the static relibc objects, the declared `env-vars`, the compiler flag variables, the `[build]` section with the cookbook's own script parts, the unpacked dependencies, the crate patches, the content of the cookbook's own tools (`cookbook_redoxer`, which sets the compiler and its flags, and the wrappers in `bin/`), and two times. The times of the directories on `PATH` stand for the toolchain and the container image. The time the source folder was made stands for an archive that was unpacked again, because `tar` restores old file times and make then takes a changed file for an unchanged one. Files edited in place, or changed by git, get new times and are left to the build tool.
- The digest does not decide whether a recipe is cooked, only what a cook starts from.
- Without a digest the folder is always emptied. That is the case on a file system or host that reports no creation time, which includes a cook on FerrionOS itself, and with more than 64 directories on `PATH`.
- Not covered, so after such a change run `make c.<recipe>`:
  - a file beside `recipe.toml` that the script reads its flags from, unless the build tool itself notices the change;
  - a source file that gets an old time: a saved copy put back, or an archive unpacked over the tree;
  - a source edited while a recipe that copies its source is cooking;
  - an undeclared environment variable, such as `REDOXER_HOST_CPPFLAGS`, and the source and commit identifiers the cookbook passes to the script;
  - a header or tool replaced in place inside the toolchain;
  - a cook in between by a cookbook from before this record, which changes the folder and leaves the record;
  - a file the source no longer has: its copy or its output stays in the build folder.
- What a script builds inside `source/` is outside the build folder and is never emptied here. For a fetched source, `make u.<recipe>` removes it.

### Stages and runtime dependencies

- The stage stays on disk until the dependency analysis has read it.
- `get_stage_dirs` lists the mandatory package's stage last, because it holds what is left over after each optional package took its files.
- `auto_deps_from_dynamic_linking` treats relibc and the libraries installed with it as always present, so they are never added as dependencies.
- `publish_packages` publishes both the `[package] dependencies` of a recipe and the dynamically linked packages `auto_deps` found.
- `package` gives a meta-package only its metadata: it has no stage and no optional packages.
- pkgar does not record empty directories, so `walk_file_tree` leaves them out of a package's file tree.

### Installing into a directory

`package_handle_push` installs a package with the remote name `local`, the name the installer hard-codes for local packages, and installs bare: no package-state metadata, no cache.

### Package trees

`walk_tree_entry` calls its operation on a root before its dependencies (unlike the recursion in `CookRecipe`), hides host packages from target trees, and reports a recipe with no data as omitted without expanding it. A duplicate entry is listed without its dependencies again. `TreeData` sums package sizes only for push trees and counts missing recipes apart from unbuilt ones.

### Build identity

`IdentifierConfig::new` takes the build timestamp from the system `date` command rather than a date library.

## Consequences

- Writing a stage or sysroot in place, without the `.tmp` rename, lets an interrupted cook leave a directory the next cook trusts.
- A changed dependency, toolchain, libc or `[build]` section makes the next cook of a recipe start from an empty build folder, even when an incremental one would have been right.
- A new kind of input that a build tool cannot notice has to join `build_inputs_digest`, or a cook can package old output.
- Adding relibc's libraries to runtime dependencies would make every package depend on the C library package.

## Where

- `src/cook/cook_build.rs`: `build`, `has_local_source`, `build_inputs_digest`, `build_deps_dir`, `clean_deps_dir`, `get_stage_dirs`, `auto_deps_from_dynamic_linking`
- `src/cook/package.rs`: `package`, `package_handle_push`
- `src/cook/tree.rs`: `TreeData`, `build_dependents`, `walk_tree_entry`, `walk_file_tree`
- `src/cook/ident.rs`: `IdentifierConfig::new`
- `src/bin/repo_builder.rs`: `publish_packages`
