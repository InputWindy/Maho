maho_add_interface_plugin(
	NAME PageStreaming
	HEADERS
		Public/PageStreaming/PageReadQueue.h
		Public/PageStreaming/PageTransfer.h
	DEPS VirtualResource Render.Interfaces RHI.Interfaces
)
