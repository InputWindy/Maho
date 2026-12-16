# The loader tests require actual C-ABI DLL boundaries. These modules do not enter the
# production manifest. No application or backend import library is linked by a test.
add_executable(MahoEngineContractTests EXCLUDE_FROM_ALL Private/Main.cpp Private/TestFramework.cpp)
target_link_libraries(MahoEngineContractTests PRIVATE MahoRuntime)
target_include_directories(MahoEngineContractTests PRIVATE Private Fixtures)
maho_attach_global_new(MahoEngineContractTests)

foreach(service IN ITEMS Paths Config Log)
	add_library(Fixture${service} MODULE EXCLUDE_FROM_ALL "Fixtures/${service}.cpp")
	set_target_properties(Fixture${service} PROPERTIES OUTPUT_NAME "${service}")
	target_link_libraries(Fixture${service} PRIVATE MahoCore)
	maho_attach_global_new(Fixture${service})
	add_dependencies(MahoEngineContractTests Fixture${service})
endforeach()

# The benchmark is a plain host process. It installs no test modules.
add_executable(MahoRuntimeBench EXCLUDE_FROM_ALL Private/RuntimeBench.cpp)
target_link_libraries(MahoRuntimeBench PRIVATE MahoRuntime)
maho_attach_global_new(MahoRuntimeBench)

set(MAHO_CONTRACT_TEST_TIMEOUT 120 CACHE STRING "Timeout in seconds for one contract test")
function(maho_add_contract_test CaseName SourceFile)
	if(NOT CaseName MATCHES "^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+$")
		message(FATAL_ERROR "Invalid contract name '${CaseName}'")
	endif()
	target_sources(MahoEngineContractTests PRIVATE "${SourceFile}")
	add_test(NAME "${CaseName}" COMMAND MahoEngineContractTests "${CaseName}")
	string(REPLACE "." "\\." pattern "${CaseName}")
	set_tests_properties("${CaseName}" PROPERTIES
		TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
		PASS_REGULAR_EXPRESSION "\\[       OK \\] ${pattern} \\(failures=0\\)")
endfunction()

maho_add_contract_test("Core.MemoryAndServices"             Private/CoreMemoryContractTests.cpp)
maho_add_contract_test("Runtime.PluginLifecycle"            Private/RuntimePluginLifecycleTests.cpp)
maho_add_contract_test("Runtime.ComputeCpu"                 Private/RuntimeComputeTests.cpp)
maho_add_contract_test("Runtime.ComputeRetirement"          Private/RuntimeComputeTests.cpp)
maho_add_contract_test("Runtime.ComputeLifecycle"           Private/RuntimeComputeTests.cpp)
maho_add_contract_test("Runtime.ComputePlanner"             Private/ComputePlannerTests.cpp)
maho_add_contract_test("Runtime.ComputePlannerOracle"       Private/ComputePlannerTests.cpp)
maho_add_contract_test("Runtime.ComputeHistory"             Private/ComputeHistoryTests.cpp)
maho_add_contract_test("Runtime.ComputeIncremental"         Private/ComputeHistoryTests.cpp)
maho_add_contract_test("Runtime.ComputeExecution"           Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputePortMapping"         Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputeGraphRetirement"     Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputeRoundTrip"           Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputeMixedRetirement"     Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputePreparedRetry"       Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputeGraphFailure"        Private/ComputeExecutionTests.cpp)
maho_add_contract_test("Runtime.ComputeProfile"             Private/ComputeExecutionTests.cpp)

maho_add_contract_test("Runtime.ComputePressure"            Private/RuntimePressureTests.cpp)
maho_add_contract_test("Runtime.ComputeFairness"            Private/RuntimePressureTests.cpp)

# Assert the failure paths in the test host itself, including the exact diagnostic.
add_test(NAME Guard.EmptySelectionFails COMMAND MahoEngineContractTests)
set_tests_properties(Guard.EmptySelectionFails PROPERTIES
	TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
	PASS_REGULAR_EXPRESSION "no case selected -- an empty selection is an error, never a pass")

add_test(NAME Guard.AssertionFailureIsReported COMMAND MahoEngineContractTests --self-test-assertion)
set_tests_properties(Guard.AssertionFailureIsReported PROPERTIES
	TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
	PASS_REGULAR_EXPRESSION "\\[  SELFTEST \\] recorded=1 failures=2"
	FAIL_REGULAR_EXPRESSION "\\[       OK \\]")
