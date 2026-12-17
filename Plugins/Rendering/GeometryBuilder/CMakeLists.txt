maho_add_interface_plugin(
	NAME GeometryBuilder
	HEADERS
		Public/GeometryBuilder/GeometryBuilder.h
		Public/GeometryBuilder/GeometryTypes.h
		Public/GeometryBuilder/GeometryFormat.h
		Public/GeometryBuilder/GeometryTopology.h
		Public/GeometryBuilder/GeometrySimplify.h
		Public/GeometryBuilder/GeometrySimplifyTypes.h
		Public/GeometryBuilder/GeometrySimplifyQuadric.h
		Public/GeometryBuilder/GeometrySimplifyReduction.h
		Public/GeometryBuilder/GeometryHierarchy.h
		Public/GeometryBuilder/GeometryHierarchyBuild.h
		Public/GeometryBuilder/GeometryHierarchyFormat.h
		Public/GeometryBuilder/GeometryHierarchyTypes.h
		Public/GeometryBuilder/GeometryHierarchyValidation.h
		Public/GeometryBuilder/GeometryCut.h
		Public/GeometryBuilder/GeometryClusterCodec.h
		Public/GeometryBuilder/GeometryPages.h
		Public/GeometryBuilder/GeometryPagesFormat.h
		Public/GeometryBuilder/GeometryPagesTypes.h
		Public/GeometryBuilder/GeometryPagesIndex.h
		Public/GeometryBuilder/GeometryPagesTree.h
		Public/GeometryBuilder/GeometryPageInstall.h
	DEPS VirtualResource StandardAssets.Interfaces
)
