# Engine test app

A headless iOS app that runs the engine end to end in the simulator: it boots OpenJ9 with the
extension host, adds an extension repository (Keiyoushi by default), installs an extension
(MangaDex by default), and lists, opens and reads a title through it, printing each step.
`.github/workflows/test.yml` runs it after every engine build and on demand.

`App/Native/haru_jvm.c` (the JNI bridge), `App/EngineCore.swift` and `App/EngineNetwork.swift`
are the same files the Haru app uses to talk to the engine.
