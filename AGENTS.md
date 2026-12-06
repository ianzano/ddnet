# Server-only scope

Limit code changes to the server. Change client code only when the request explicitly calls for it.

# Keeping upstream merges easy

Prefer making code changes in `src/schnupp`. If you must change code outside that directory, place `//<schnupp>` immediately before each changed block and `//</schnupp>` immediately after it so the changes are easy to find.

Mirror the directory structure of `src` under `src/schnupp` for files that correspond to upstream files. For example, an extension to `src/game/client/components/foo.cpp` belongs under `src/schnupp/game/client/components/`.

For substantial extensions to an existing class, prefer implementing the extension in a class under `src/schnupp`. Have the existing class hold an instance of the new class and delegate to it to minimize changes to the original class.

Place any additional libraries under `ddnet-libs-schnupp` at the repository root.

Prefix all custom configuration variable names with `schnupp_`.
