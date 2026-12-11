# `Sequencer.dll` -- declarative multi-track cut-scene timeline runtime: transform / animation /
# camera-cut / material-parameter / audio / event tracks, Step-Linear-Cubic key interpolation, and
# exact half-open event windows `(Prev, Curr]` including loop-wrap unwrapping.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Sequencer.dll`):
#   INTERFACE_DEPS  Math            (`FVec3` / `FQuat` in every key and override)
#   PRIVATE_DEPS    Log.Interfaces  (log macros resolve through the service registry: header only)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# The plugin deliberately has no editor, no graph and no script: a sequence is a flat track array and a
# track is a flat key array. That is what makes "an event fires exactly once per crossing" a property
# of one loop over one array instead of an emergent behaviour of an evaluation graph.
maho_add_plugin(
	NAME Sequencer
	TYPE Runtime
	HEADERS
		Public/Sequencer/ISequencer.h
	SOURCES
		Private/SequencerModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
