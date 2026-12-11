# Direct ELF dependencies between patch modules. Each registry has one owner.
deps_core/file := core/errorhandling core/synch
deps_core/handle := core/errorhandling core/file core/processthreads core/synch
deps_core/libraryloader := core/errorhandling core/processthreads core/synch
deps_core/localization := core/errorhandling
deps_core/memory := xmem
deps_core/processthreads := core/errorhandling
deps_core/processtopology := core/processthreads
deps_core/string := core/errorhandling crt/string
deps_core/synch := core/processthreads core/errorhandling
deps_core/sysinfo := core/errorhandling
deps_core/timezone := core/errorhandling
deps_crt/filesystem := core/file
deps_crt/runtime := core/processenvironment
deps_d3d12_xs := xmem
deps_window := gameinput
deps_xcrdapi := xmem
