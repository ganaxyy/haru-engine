# haru-engine

Builds the Java engine that the Haru iOS reader embeds to run Tachiyomi/Mihon extensions on the
phone itself. This repository holds only the build workflow. Everything it builds is open source and
fetched from its original location at a pinned commit:

| What | From | Licence |
|---|---|---|
| Extension host and iOS build scripts | [leros1337/oneechan-runtime](https://github.com/leros1337/oneechan-runtime) at a pinned commit (see `RUNTIME_COMMIT` in the workflow) | MPL-2.0 |
| Eclipse OpenJ9 0.61.0 and OMR (interpreter only, no JIT) | github.com/eclipse-openj9 | EPL-2.0 or Apache-2.0 |
| OpenJDK 21 class library | github.com/ibmruntimes/openj9-openjdk-jdk21 | GPL-2.0 with Classpath Exception |
| Suwayomi's Android compatibility layer (inside the host) | github.com/Suwayomi/Suwayomi-Server | MPL-2.0 |

Each run of `.github/workflows/build.yml` publishes a release with `haru-engine-ios-arm64.tar.gz` (iPhone) and `haru-engine-iossim-arm64.tar.gz` (Apple silicon simulator), each laid out as:

| Path | Content |
|---|---|
| `lib/libopenj9.a` | The VM and the JDK's native libraries, prelinked into one static archive |
| `link-flags.txt` | Linker flags for the app (`-force_load lib/libopenj9.a` plus system libraries) |
| `include/` | `jni.h` and `jni_md.h` |
| `jre/` | The jlinked `java.home`, including the VM options file |
| `host/oneechan-host.jar` | The extension host |
| `licenses/` | Licence and notice files of the linked components |
| `VERSION` | Exact sources and the run that built it |

One change from the upstream recipe: IBM Semeru 21.0.12.15 (the same OpenJ9 and JDK release)
packs the runtime image, instead of a separate macOS build of OpenJ9.
