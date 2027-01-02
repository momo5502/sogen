#include "std_include.hpp"
#include "syscall_dispatcher.hpp"
#include "clipboard_messages.hpp"
#include "cpu_context.hpp"
#include "emulator_utils.hpp"
#include "syscall_utils.hpp"
#include "devices/console.hpp"

#include <numeric>
#include <cwctype>
#include <algorithm>
#include <utils/time.hpp>
#include <utils/finally.hpp>

namespace sogen
{

    namespace syscalls
    {
        // syscalls/event.cpp:
        NTSTATUS handle_NtSetEvent(const syscall_context& c, uint64_t handle, emulator_object<LONG> previous_state);
        NTSTATUS handle_NtPulseEvent(const syscall_context& c, uint64_t handle, emulator_object<LONG> previous_state);
        NTSTATUS handle_NtTraceEvent();
        NTSTATUS handle_NtQueryEvent(const syscall_context& c, handle event_handle, uint32_t event_information_class,
                                     emulator_object<EVENT_BASIC_INFORMATION> event_information, uint32_t event_information_length,
                                     emulator_object<uint32_t> return_length);
        NTSTATUS handle_NtClearEvent(const syscall_context& c, handle event_handle);
        NTSTATUS handle_NtResetEvent(const syscall_context& c, handle event_handle, emulator_object<LONG> previous_state);
        NTSTATUS handle_NtCreateEvent(const syscall_context& c, emulator_object<handle> event_handle, ACCESS_MASK desired_access,
                                      emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, EVENT_TYPE event_type,
                                      BOOLEAN initial_state);
        NTSTATUS handle_NtOpenEvent(const syscall_context& c, emulator_object<uint64_t> event_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);

        // syscalls/debug.cpp
        NTSTATUS handle_NtCreateDebugObject(const syscall_context& c, emulator_object<handle> debug_object_handle,
                                            ACCESS_MASK desired_access,
                                            emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, ULONG flags);
        NTSTATUS handle_NtWaitForDebugEvent(const syscall_context& c, handle debug_handle, BOOLEAN alertable,
                                            emulator_object<LARGE_INTEGER> timeout, emulator_pointer state_change);
        NTSTATUS handle_NtDebugContinue(const syscall_context& c, handle debug_handle, emulator_object<CLIENT_ID64> client_id,
                                        NTSTATUS continue_status);
        NTSTATUS handle_NtSetInformationDebugObject(const syscall_context& c, handle debug_handle, ULONG information_class,
                                                    emulator_pointer information, ULONG length, emulator_object<ULONG> return_length);
        NTSTATUS handle_NtRemoveProcessDebug(const syscall_context& c, handle process_handle, handle debug_handle);

        // syscalls/exception.cpp
        NTSTATUS handle_NtRaiseHardError(const syscall_context& c, NTSTATUS error_status, ULONG number_of_parameters,
                                         ULONG unicode_string_parameter_mask, uint64_t parameters,
                                         HARDERROR_RESPONSE_OPTION valid_response_option, emulator_object<HARDERROR_RESPONSE> response);
        NTSTATUS handle_NtRaiseException(const syscall_context& c,
                                         emulator_object<EMU_EXCEPTION_RECORD<EmulatorTraits<Emu64>>> exception_record,
                                         emulator_object<CONTEXT64> thread_context, BOOLEAN handle_exception);

        // syscalls/file.cpp
        // Validates an I/O completion event, resolving the handle before checking the type of the object it names.
        NTSTATUS check_completion_event(const syscall_context& c, handle event);
        NTSTATUS handle_file_io_control(const syscall_context& c, const file& f, handle event, emulator_pointer apc_routine,
                                        emulator_pointer apc_context,
                                        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG io_control_code,
                                        emulator_pointer input_buffer, ULONG input_buffer_length, emulator_pointer output_buffer,
                                        ULONG output_buffer_length);
        NTSTATUS handle_NtSetInformationFile(const syscall_context& c, handle file_handle,
                                             emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                             uint64_t file_information, ULONG length, FILE_INFORMATION_CLASS info_class);
        NTSTATUS handle_NtQueryVolumeInformationFile(const syscall_context& c, handle file_handle,
                                                     emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                                     uint64_t fs_information, ULONG length, FS_INFORMATION_CLASS fs_information_class);
        NTSTATUS handle_NtQueryDirectoryFileEx(const syscall_context& c, handle file_handle, handle event_handle,
                                               EMULATOR_CAST(emulator_pointer, PIO_APC_ROUTINE) apc_routine, emulator_pointer apc_context,
                                               emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                               uint64_t file_information, uint32_t length, uint32_t info_class, ULONG query_flags,
                                               emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> file_name);
        NTSTATUS handle_NtQueryDirectoryFile(const syscall_context& c, handle file_handle, handle event_handle,
                                             EMULATOR_CAST(emulator_pointer, PIO_APC_ROUTINE) apc_routine, emulator_pointer apc_context,
                                             emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                             uint64_t file_information, uint32_t length, uint32_t info_class, BOOLEAN return_single_entry,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> file_name, BOOLEAN restart_scan);
        NTSTATUS handle_NtQueryInformationFile(const syscall_context& c, handle file_handle,
                                               emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                               uint64_t file_information, uint32_t length, uint32_t info_class);
        NTSTATUS handle_NtQueryInformationByName(const syscall_context& c,
                                                 emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                 emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                                 uint64_t file_information, uint32_t length, uint32_t info_class);
        NTSTATUS handle_NtReadFile(const syscall_context& c, handle file_handle, uint64_t /*event*/, uint64_t /*apc_routine*/,
                                   uint64_t /*apc_context*/, emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                   uint64_t buffer, ULONG length, emulator_object<LARGE_INTEGER> /*byte_offset*/,
                                   emulator_object<ULONG> /*key*/);
        NTSTATUS handle_NtWriteFile(const syscall_context& c, handle file_handle, uint64_t /*event*/, uint64_t /*apc_routine*/,
                                    uint64_t /*apc_context*/, emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                    uint64_t buffer, ULONG length, emulator_object<LARGE_INTEGER> /*byte_offset*/,
                                    emulator_object<ULONG> /*key*/);
        NTSTATUS handle_NtCancelIoFile(const syscall_context& c, handle file_handle,
                                       emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block);
        NTSTATUS handle_NtCancelIoFileEx(const syscall_context& c, handle file_handle,
                                         emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_request_to_cancel,
                                         emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block);
        NTSTATUS handle_NtCopyFileChunk(const syscall_context& c, handle source_handle, handle destination_handle, handle event_handle,
                                        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG length,
                                        emulator_object<LARGE_INTEGER> source_offset, emulator_object<LARGE_INTEGER> destination_offset,
                                        emulator_object<ULONG> source_key, emulator_object<ULONG> destination_key, ULONG flags);
        NTSTATUS handle_NtLockFile(const syscall_context& c, handle file_handle, handle event_handle, uint64_t apc_routine,
                                   uint64_t apc_context, emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                   emulator_object<LARGE_INTEGER> byte_offset, emulator_object<LARGE_INTEGER> length, ULONG key,
                                   BOOLEAN fail_immediately, BOOLEAN exclusive_lock);
        NTSTATUS handle_NtUnlockFile(const syscall_context& c, handle file_handle,
                                     emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                     emulator_object<LARGE_INTEGER> byte_offset, emulator_object<LARGE_INTEGER> length, ULONG key);
        NTSTATUS handle_NtCreateFile(const syscall_context& c, emulator_object<handle> file_handle, ACCESS_MASK desired_access,
                                     emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                     emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> /*io_status_block*/,
                                     emulator_object<LARGE_INTEGER> /*allocation_size*/, ULONG /*file_attributes*/, ULONG /*share_access*/,
                                     ULONG create_disposition, ULONG create_options, uint64_t ea_buffer, ULONG ea_length);
        NTSTATUS handle_NtQueryAttributesFile(const syscall_context& c,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              emulator_object<FILE_BASIC_INFORMATION> file_information);
        NTSTATUS handle_NtQueryFullAttributesFile(const syscall_context& c,
                                                  emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                  emulator_object<FILE_NETWORK_OPEN_INFORMATION> file_information);
        NTSTATUS handle_NtOpenFile(const syscall_context& c, emulator_object<handle> file_handle, ACCESS_MASK desired_access,
                                   emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                   emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG share_access,
                                   ULONG open_options);
        NTSTATUS handle_NtOpenDirectoryObject(const syscall_context& c, emulator_object<handle> directory_handle,
                                              ACCESS_MASK /*desired_access*/,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtCreateDirectoryObject(const syscall_context& /*c*/, emulator_object<handle> /*directory_handle*/,
                                                ACCESS_MASK /*desired_access*/,
                                                emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtOpenSymbolicLinkObject(const syscall_context& c, emulator_object<handle> link_handle,
                                                 ACCESS_MASK /*desired_access*/,
                                                 emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtQuerySymbolicLinkObject(const syscall_context& c, handle link_handle,
                                                  emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> link_target,
                                                  emulator_object<ULONG> returned_length);
        NTSTATUS handle_NtCreateNamedPipeFile(const syscall_context& c, emulator_object<handle> file_handle, ULONG desired_access,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG share_access,
                                              ULONG create_disposition, ULONG create_options, ULONG named_pipe_type, ULONG read_mode,
                                              ULONG completion_mode, ULONG maximum_instances, ULONG inbound_quota, ULONG outbound_quota,
                                              emulator_object<LARGE_INTEGER> default_timeout);
        NTSTATUS handle_NtFsControlFile(const syscall_context& c, handle file_handle, handle event, emulator_pointer apc_routine,
                                        emulator_pointer apc_context,
                                        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG fs_control_code,
                                        emulator_pointer input_buffer, ULONG input_buffer_length, emulator_pointer output_buffer,
                                        ULONG output_buffer_length);
        NTSTATUS handle_NtFlushBuffersFile(const syscall_context& c, handle file_handle,
                                           emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> /*io_status_block*/);
        NTSTATUS handle_NtGetCachedSigningLevel(const syscall_context& c, handle file_handle, emulator_object<ULONG> flags,
                                                emulator_object<UCHAR> signing_level, uint64_t thumbprint,
                                                emulator_object<ULONG> thumbprint_size, emulator_object<ULONG> thumbprint_algorithm);
        NTSTATUS handle_NtCompareSigningLevels(const syscall_context& c, UCHAR current_level, UCHAR required_level);
        NTSTATUS handle_NtSetCachedSigningLevel();

        // syscalls/locale.cpp:
        NTSTATUS handle_NtInitializeNlsFiles(const syscall_context& c, emulator_object<uint64_t> base_address,
                                             emulator_object<LCID> default_locale_id,
                                             emulator_object<LARGE_INTEGER> /*default_casing_table_size*/);
        NTSTATUS handle_NtQueryDefaultLocale(const syscall_context&, BOOLEAN /*user_profile*/, emulator_object<LCID> default_locale_id);
        NTSTATUS handle_NtGetNlsSectionPtr(const syscall_context& c, ULONG section_type, ULONG section_data,
                                           emulator_pointer /*context_data*/, emulator_object<uint64_t> section_pointer,
                                           emulator_object<uint64_t> section_size);
        NTSTATUS handle_NtGetMUIRegistryInfo();
        NTSTATUS handle_NtIsUILanguageComitted();
        uint64_t handle_NtUserActivateKeyboardLayout(const syscall_context& c, uint64_t keyboard_layout, uint32_t flags);
        uint64_t handle_NtUserLoadKeyboardLayoutEx(const syscall_context& c, handle file, uint32_t table_offset, emulator_pointer tables,
                                                   uint64_t old_keyboard_layout,
                                                   emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> keyboard_layout_id,
                                                   uint32_t new_keyboard_layout, uint32_t flags);
        uint64_t handle_NtUserGetKeyboardLayout(const syscall_context& c, uint32_t thread_id);
        uint32_t handle_NtUserGetKeyboardLayoutList(const syscall_context& c, uint32_t buffer_count, emulator_pointer keyboard_layouts);
        BOOL handle_NtUserGetKeyboardLayoutName(const syscall_context& c, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> name);
        NTSTATUS handle_NtQueryDefaultUILanguage(const syscall_context&, emulator_object<LANGID> language_id);
        NTSTATUS handle_NtQueryInstallUILanguage(const syscall_context&, emulator_object<LANGID> language_id);

        // syscalls/memory.cpp:
        NTSTATUS handle_NtQueryVirtualMemory(const syscall_context& c, handle process_handle, uint64_t base_address, uint32_t info_class,
                                             uint64_t memory_information, uint64_t memory_information_length,
                                             emulator_object<uint64_t> return_length);
        NTSTATUS handle_NtProtectVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                               emulator_object<uint32_t> bytes_to_protect, uint32_t protection,
                                               emulator_object<uint32_t> old_protection);
        NTSTATUS handle_NtAllocateVirtualMemoryEx(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                                  emulator_object<uint64_t> bytes_to_allocate, uint32_t allocation_type,
                                                  uint32_t page_protection, emulator_object<MEM_EXTENDED_PARAMETER64> extended_parameters,
                                                  ULONG extended_parameter_count);
        NTSTATUS handle_NtAllocateVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                                uint64_t zero_bits, emulator_object<uint64_t> bytes_to_allocate, uint32_t allocation_type,
                                                uint32_t page_protection);
        NTSTATUS handle_NtFreeVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                            emulator_object<uint64_t> bytes_to_allocate, uint32_t free_type);
        NTSTATUS handle_NtReadVirtualMemory(const syscall_context& c, handle process_handle, emulator_pointer base_address,
                                            emulator_pointer buffer, uint64_t number_of_bytes_to_read,
                                            emulator_object<uint64_t> number_of_bytes_read);
        NTSTATUS handle_NtWriteVirtualMemory(const syscall_context& c, handle process_handle, emulator_pointer base_address,
                                             emulator_pointer buffer, uint64_t number_of_bytes_to_write,
                                             emulator_object<uint64_t> number_of_bytes_write);
        NTSTATUS handle_NtSetInformationVirtualMemory();
        NTSTATUS handle_NtGetWriteWatch(const syscall_context& c, handle process_handle, ULONG flags, uint64_t base_address,
                                        uint64_t region_size, uint64_t addresses, emulator_object<uint64_t> count,
                                        emulator_object<ULONG> granularity);
        NTSTATUS handle_NtResetWriteWatch(const syscall_context& c, handle process_handle, uint64_t base_address, uint64_t region_size);
        BOOL handle_NtLockVirtualMemory();
        NTSTATUS handle_NtUnlockVirtualMemory();
        NTSTATUS handle_NtFlushVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                             emulator_object<uint64_t> region_size,
                                             emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block);

        // syscalls/mutant.cpp:
        NTSTATUS handle_NtReleaseMutant(const syscall_context& c, handle mutant_handle, emulator_object<LONG> previous_count);
        NTSTATUS handle_NtOpenMutant(const syscall_context& c, emulator_object<handle> mutant_handle, ACCESS_MASK desired_access,
                                     emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtCreateMutant(const syscall_context& c, emulator_object<handle> mutant_handle, ACCESS_MASK desired_access,
                                       emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, BOOLEAN initial_owner);
        NTSTATUS handle_NtQueryMutant(const syscall_context& c, handle mutant_handle, ULONG mutant_information_class,
                                      uint64_t mutant_information, ULONG mutant_information_length, emulator_object<ULONG> return_length);

        // syscalls/namespace.cpp:
        NTSTATUS handle_NtCreatePrivateNamespace(const syscall_context& c, emulator_object<handle> namespace_handle,
                                                 ACCESS_MASK desired_access,
                                                 emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                 emulator_object<OBJECT_BOUNDARY_DESCRIPTOR> boundary_descriptor);

        NTSTATUS handle_NtOpenPrivateNamespace(const syscall_context& c, emulator_object<handle> namespace_handle,
                                               ACCESS_MASK desired_access,
                                               emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                               emulator_object<OBJECT_BOUNDARY_DESCRIPTOR> boundary_descriptor);
        NTSTATUS handle_NtDeletePrivateNamespace(const syscall_context& c, handle namespace_handle);

        // syscalls/object.cpp:
        NTSTATUS handle_NtClose(const syscall_context& c, handle h);
        NTSTATUS handle_NtDuplicateObject(const syscall_context& c, handle source_process_handle, handle source_handle,
                                          handle target_process_handle, emulator_object<handle> target_handle, ACCESS_MASK desired_access,
                                          ULONG handle_attributes, ULONG options);
        NTSTATUS handle_NtQueryObject(const syscall_context& c, handle handle, OBJECT_INFORMATION_CLASS object_information_class,
                                      emulator_pointer object_information, ULONG object_information_length,
                                      emulator_object<ULONG> return_length);
        NTSTATUS handle_NtCompareObjects(const syscall_context& c, handle first, handle second);
        DWORD handle_NtUserMsgWaitForMultipleObjectsEx(const syscall_context& c, ULONG count, emulator_object<handle> handles,
                                                       DWORD timeout, DWORD wake_mask, DWORD flags);
        DWORD completion_NtUserMsgWaitForMultipleObjectsEx(const syscall_context& c, ULONG count, emulator_object<handle> handles,
                                                           DWORD timeout, DWORD wake_mask, DWORD flags);
        NTSTATUS handle_NtWaitForMultipleObjects(const syscall_context& c, ULONG count, emulator_object<handle> handles,
                                                 WAIT_TYPE wait_type, BOOLEAN alertable, emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtWaitForMultipleObjects32(const syscall_context& c, ULONG count, emulator_object<uint32_t> handles,
                                                   WAIT_TYPE wait_type, BOOLEAN alertable, emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtWaitForSingleObject(const syscall_context& c, handle h, BOOLEAN alertable,
                                              emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtSignalAndWaitForSingleObject(const syscall_context& c, handle signal_handle, handle wait_handle,
                                                       BOOLEAN alertable, emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtSetInformationObject(const syscall_context& c, handle handle, OBJECT_INFORMATION_CLASS object_information_class,
                                               emulator_pointer object_information, ULONG object_information_length);
        NTSTATUS handle_NtQuerySecurityObject(const syscall_context& c, handle /*h*/, SECURITY_INFORMATION /*security_information*/,
                                              emulator_pointer security_descriptor, ULONG length, emulator_object<ULONG> length_needed);
        NTSTATUS handle_NtSetSecurityObject(const syscall_context& c, handle h, SECURITY_INFORMATION /*security_information*/,
                                            emulator_pointer /*security_descriptor*/);

        // syscalls/port.cpp:
        NTSTATUS handle_NtConnectPort(const syscall_context& c, emulator_object<handle> client_port_handle,
                                      emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> server_port_name,
                                      emulator_object<SECURITY_QUALITY_OF_SERVICE> /*security_qos*/,
                                      emulator_object<PORT_VIEW64> client_shared_memory,
                                      emulator_object<REMOTE_PORT_VIEW64> /*server_shared_memory*/,
                                      emulator_object<ULONG> /*maximum_message_length*/, emulator_pointer connection_info,
                                      emulator_object<ULONG> connection_info_length);
        NTSTATUS handle_NtSecureConnectPort(const syscall_context& c, emulator_object<handle> client_port_handle,
                                            emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> server_port_name,
                                            emulator_object<SECURITY_QUALITY_OF_SERVICE> security_qos,
                                            emulator_object<PORT_VIEW64> client_shared_memory, emulator_pointer /*server_sid*/,
                                            emulator_object<REMOTE_PORT_VIEW64> server_shared_memory,
                                            emulator_object<ULONG> maximum_message_length, emulator_pointer connection_info,
                                            emulator_object<ULONG> connection_info_length);
        NTSTATUS handle_NtAlpcCreatePort(const syscall_context& c, emulator_object<handle> port_handle,
                                         emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                         emulator_object<ALPC_PORT_ATTRIBUTES<EmulatorTraits<Emu64>>> port_attributes);
        NTSTATUS handle_NtAlpcConnectPort(const syscall_context& c, emulator_object<handle> port_handle,
                                          emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> server_port_name,
                                          emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> /*object_attributes*/,
                                          emulator_object<ALPC_PORT_ATTRIBUTES<EmulatorTraits<Emu64>>> port_attributes, ULONG /*flags*/,
                                          emulator_pointer /*required_server_sid*/, emulator_pointer /*connection_message*/,
                                          emulator_object<EmulatorTraits<Emu64>::SIZE_T> /*buffer_length*/,
                                          emulator_pointer /*out_message_attributes*/, emulator_pointer /*in_message_attributes*/,
                                          emulator_object<LARGE_INTEGER> /*timeout*/);
        NTSTATUS handle_NtAlpcConnectPortEx(const syscall_context& c, emulator_object<handle> port_handle,
                                            emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> connection_port_object_attributes,
                                            emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> /*client_port_object_attributes*/,
                                            emulator_object<ALPC_PORT_ATTRIBUTES<EmulatorTraits<Emu64>>> port_attributes, ULONG flags,
                                            emulator_pointer /*server_security_requirements*/, emulator_pointer connection_message,
                                            emulator_object<EmulatorTraits<Emu64>::SIZE_T> buffer_length,
                                            emulator_pointer out_message_attributes, emulator_pointer in_message_attributes,
                                            emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtAlpcSendWaitReceivePort(const syscall_context& c, handle port_handle, ULONG /*flags*/,
                                                  emulator_object<PORT_MESSAGE64> send_message,
                                                  emulator_object<ALPC_MESSAGE_ATTRIBUTES>
                                                  /*send_message_attributes*/,
                                                  emulator_object<PORT_MESSAGE64> receive_message,
                                                  emulator_object<EmulatorTraits<Emu64>::SIZE_T> /*buffer_length*/,
                                                  emulator_object<ALPC_MESSAGE_ATTRIBUTES>
                                                  /*receive_message_attributes*/,
                                                  emulator_object<LARGE_INTEGER> /*timeout*/);
        NTSTATUS handle_NtAlpcDisconnectPort(const syscall_context& c, handle port_handle, ULONG flags);
        NTSTATUS handle_NtAlpcQueryInformation(const syscall_context& c, handle port_handle, uint32_t port_information_class,
                                               emulator_pointer port_information, uint32_t length, emulator_object<ULONG> return_length);
        NTSTATUS handle_NtAlpcQueryInformationMessage(const syscall_context& c, handle port_handle,
                                                      emulator_object<PORT_MESSAGE64> port_message, uint32_t message_information_class,
                                                      emulator_pointer message_information, uint32_t length,
                                                      emulator_object<ULONG> return_length);
        NTSTATUS handle_NtAlpcSetInformation(const syscall_context& c, handle port_handle, uint32_t port_information_class,
                                             emulator_pointer port_information, uint32_t length);
        NTSTATUS handle_NtAlpcCreateSecurityContext(const syscall_context& c, handle port_handle, ULONG flags,
                                                    emulator_object<ALPC_SECURITY_ATTR<EmulatorTraits<Emu64>>> security_attribute);
        NTSTATUS handle_NtAlpcDeleteSecurityContext(const syscall_context& c, handle port_handle, ULONG flags, handle context_handle);
        NTSTATUS handle_NtAlpcCreateResourceReserve(const syscall_context& c, handle port_handle, ULONG flags, uint64_t message_size,
                                                    emulator_object<ULONG> resource_id);
        NTSTATUS handle_NtAlpcDeleteResourceReserve(const syscall_context& c, handle port_handle, ULONG flags, ULONG resource_id);
        NTSTATUS handle_NtAlpcCreatePortSection(const syscall_context& c, handle port_handle, ULONG flags, handle section_handle,
                                                uint64_t section_size, emulator_object<handle> alpc_section_handle,
                                                emulator_object<uint64_t> actual_section_size);
        NTSTATUS handle_NtAlpcDeletePortSection(const syscall_context& c, handle port_handle, ULONG flags, handle section_handle);
        NTSTATUS handle_NtAlpcCreateSectionView(const syscall_context& c, handle port_handle, ULONG flags,
                                                emulator_object<ALPC_DATA_VIEW_ATTR<EmulatorTraits<Emu64>>> view_attributes);
        NTSTATUS handle_NtAlpcDeleteSectionView(const syscall_context& c, handle port_handle, ULONG flags, uint64_t view_base);

        // syscalls/process.cpp:
        NTSTATUS handle_NtQueryInformationProcess(const syscall_context& c, handle process_handle, uint32_t info_class,
                                                  uint64_t process_information, uint32_t process_information_length,
                                                  emulator_object<uint32_t> return_length);
        NTSTATUS handle_NtSetInformationProcess(const syscall_context& c, handle process_handle, uint32_t info_class,
                                                uint64_t process_information, uint32_t process_information_length);
        NTSTATUS handle_NtOpenProcess(const syscall_context& c, emulator_object<handle> process_handle, ACCESS_MASK desired_access,
                                      emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                      emulator_object<CLIENT_ID64> client_id);
        NTSTATUS handle_NtOpenProcessToken(const syscall_context&, handle process_handle, ACCESS_MASK /*desired_access*/,
                                           emulator_object<handle> token_handle);
        NTSTATUS handle_NtOpenProcessTokenEx(const syscall_context& c, handle process_handle, ACCESS_MASK desired_access,
                                             ULONG /*handle_attributes*/, emulator_object<handle> token_handle);
        NTSTATUS handle_NtTerminateProcess(const syscall_context& c, handle process_handle, NTSTATUS exit_status);
        NTSTATUS handle_NtCreateUserProcess(const syscall_context& c, emulator_object<handle> process_handle,
                                            emulator_object<handle> thread_handle, ACCESS_MASK process_desired_access,
                                            ACCESS_MASK thread_desired_access,
                                            emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> process_object_attributes,
                                            emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> thread_object_attributes,
                                            ULONG process_flags, ULONG thread_flags,
                                            emulator_object<RTL_USER_PROCESS_PARAMETERS64> process_parameters,
                                            emulator_object<PS_CREATE_INFO<EmulatorTraits<Emu64>>> create_info,
                                            emulator_object<PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>> attribute_list);
        NTSTATUS handle_NtFlushProcessWriteBuffers(const syscall_context& c);

        // syscalls/registry.cpp:
        NTSTATUS handle_NtOpenKey(const syscall_context& c, emulator_object<handle> key_handle, ACCESS_MASK /*desired_access*/,
                                  emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtOpenKeyEx(const syscall_context& c, emulator_object<handle> key_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, ULONG /*open_options*/);
        NTSTATUS handle_NtQueryKey(const syscall_context& c, handle key_handle, KEY_INFORMATION_CLASS key_information_class,
                                   uint64_t key_information, ULONG length, emulator_object<ULONG> result_length);
        NTSTATUS handle_NtQueryValueKey(const syscall_context& c, handle key_handle,
                                        emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name,
                                        KEY_VALUE_INFORMATION_CLASS key_value_information_class, uint64_t key_value_information,
                                        ULONG length, emulator_object<ULONG> result_length);
        NTSTATUS handle_NtQueryMultipleValueKey(const syscall_context& c, handle key_handle, emulator_object<KEY_VALUE_ENTRY> value_entries,
                                                ULONG entry_count, uint64_t value_buffer, emulator_object<ULONG> buffer_length,
                                                emulator_object<ULONG> required_buffer_length);
        NTSTATUS handle_NtCreateKey(const syscall_context& c, emulator_object<handle> key_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, ULONG /*title_index*/,
                                    emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> /*class*/, ULONG /*create_options*/,
                                    emulator_object<ULONG> /*disposition*/);
        NTSTATUS handle_NtSetValueKey(const syscall_context& c, handle key_handle,
                                      emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name, ULONG /*title_index*/, ULONG type,
                                      uint64_t data, ULONG data_size);
        NTSTATUS handle_NtDeleteValueKey(const syscall_context& c, handle key_handle,
                                         emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name);
        NTSTATUS handle_NtDeleteKey(const syscall_context& c, handle key_handle);
        NTSTATUS handle_NtFlushKey(const syscall_context& c, handle key_handle);
        NTSTATUS handle_NtNotifyChangeKey(const syscall_context& c, handle key_handle, handle event, uint64_t apc_routine,
                                          uint64_t apc_context, uint64_t io_status_block, ULONG completion_filter, BOOLEAN watch_tree,
                                          uint64_t buffer, ULONG buffer_size, BOOLEAN asynchronous);
        NTSTATUS handle_NtNotifyChangeMultipleKeys(const syscall_context& c, handle master_key_handle, ULONG count,
                                                   uint64_t subordinate_objects, handle event, uint64_t apc_routine, uint64_t apc_context,
                                                   uint64_t io_status_block, ULONG completion_filter, BOOLEAN watch_tree, uint64_t buffer,
                                                   ULONG buffer_size, BOOLEAN asynchronous);
        NTSTATUS handle_NtCreateRegistryTransaction(const syscall_context& c, emulator_object<handle> transaction_handle,
                                                    ACCESS_MASK desired_access,
                                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                    ULONG create_options);
        NTSTATUS handle_NtOpenRegistryTransaction(const syscall_context& c, emulator_object<handle> transaction_handle,
                                                  ACCESS_MASK desired_access,
                                                  emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtSetInformationKey(const syscall_context& c, handle key_handle, KEY_SET_INFORMATION_CLASS key_information_class,
                                            uint64_t key_information, ULONG length);
        NTSTATUS handle_NtEnumerateKey(const syscall_context& c, handle key_handle, ULONG index,
                                       KEY_INFORMATION_CLASS key_information_class, uint64_t key_information, ULONG length,
                                       emulator_object<ULONG> result_length);
        NTSTATUS handle_NtEnumerateValueKey(const syscall_context& c, handle key_handle, ULONG index,
                                            KEY_VALUE_INFORMATION_CLASS key_value_information_class, uint64_t key_value_information,
                                            ULONG length, emulator_object<ULONG> result_length);

        // syscalls/section.cpp:
        NTSTATUS handle_NtCreateSection(const syscall_context& c, emulator_object<handle> section_handle, ACCESS_MASK desired_access,
                                        emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                        emulator_object<ULARGE_INTEGER> maximum_size, ULONG section_page_protection,
                                        ULONG allocation_attributes, handle file_handle);
        NTSTATUS handle_NtCreateSectionEx(const syscall_context& c, emulator_object<handle> section_handle, ACCESS_MASK desired_access,
                                          emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                          emulator_object<ULARGE_INTEGER> maximum_size, ULONG section_page_protection,
                                          ULONG allocation_attributes, handle file_handle,
                                          emulator_object<MEM_EXTENDED_PARAMETER64> extended_parameters, ULONG extended_parameter_count);
        NTSTATUS handle_NtOpenSection(const syscall_context& c, emulator_object<handle> section_handle, ACCESS_MASK /*desired_access*/,
                                      emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtQuerySection(const syscall_context& c, handle section_handle, SECTION_INFORMATION_CLASS section_information_class,
                                       uint64_t section_information, EmulatorTraits<Emu64>::SIZE_T section_information_length,
                                       emulator_object<EmulatorTraits<Emu64>::SIZE_T> result_length);
        NTSTATUS handle_NtMapViewOfSection(const syscall_context& c, handle section_handle, handle process_handle,
                                           emulator_object<uint64_t> base_address,
                                           EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) /*zero_bits*/,
                                           EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T) /*commit_size*/,
                                           emulator_object<LARGE_INTEGER> /*section_offset*/,
                                           emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                           SECTION_INHERIT /*inherit_disposition*/, ULONG /*allocation_type*/, ULONG /*win32_protect*/);
        NTSTATUS handle_NtMapViewOfSectionEx(const syscall_context& c, handle section_handle, handle process_handle,
                                             emulator_object<uint64_t> base_address, emulator_object<LARGE_INTEGER> section_offset,
                                             emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                             ULONG allocation_type, ULONG page_protection,
                                             uint64_t extended_parameters, // PMEM_EXTENDED_PARAMETER
                                             ULONG extended_parameter_count);
        NTSTATUS handle_NtUnmapViewOfSection(const syscall_context& c, handle process_handle, uint64_t base_address);
        NTSTATUS handle_NtUnmapViewOfSectionEx(const syscall_context& c, handle process_handle, uint64_t base_address, ULONG /*flags*/);
        NTSTATUS handle_NtAreMappedFilesTheSame(const syscall_context& c, uint64_t file1_mapped_as_an_image, uint64_t file2_mapped_as_file);

        // syscalls/semaphore.cpp:
        NTSTATUS handle_NtOpenSemaphore(const syscall_context& c, emulator_object<handle> semaphore_handle, ACCESS_MASK /*desired_access*/,
                                        emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtReleaseSemaphore(const syscall_context& c, handle semaphore_handle, LONG release_count,
                                           emulator_object<LONG> previous_count);
        NTSTATUS handle_NtCreateSemaphore(const syscall_context& c, emulator_object<handle> semaphore_handle,
                                          ACCESS_MASK /*desired_access*/,
                                          emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, LONG initial_count,
                                          LONG maximum_count);
        NTSTATUS handle_NtQuerySemaphore(const syscall_context& c, handle semaphore_handle, ULONG semaphore_information_class,
                                         emulator_object<SEMAPHORE_BASIC_INFORMATION> semaphore_information,
                                         ULONG semaphore_information_length, emulator_object<ULONG> return_length);

        // syscalls/system.cpp:
        NTSTATUS handle_NtQuerySystemInformation(const syscall_context& c, uint32_t info_class, uint64_t system_information,
                                                 uint32_t system_information_length, emulator_object<uint32_t> return_length);
        NTSTATUS handle_NtQuerySystemInformationEx(const syscall_context& c, uint32_t info_class, uint64_t input_buffer,
                                                   uint32_t input_buffer_length, uint64_t system_information,
                                                   uint32_t system_information_length, emulator_object<uint32_t> return_length);
        NTSTATUS handle_NtSetSystemInformation();
        NTSTATUS handle_NtPowerInformation(const syscall_context& c, uint32_t information_level, uint64_t input_buffer,
                                           uint32_t input_buffer_length, uint64_t output_buffer, uint32_t output_buffer_length);

        // syscalls/thread.cpp:
        NTSTATUS handle_NtSetInformationThread(const syscall_context& c, handle thread_handle, THREADINFOCLASS info_class,
                                               uint64_t thread_information, uint32_t thread_information_length);

        NTSTATUS handle_NtQueryInformationThread(const syscall_context& c, handle thread_handle, uint32_t info_class,
                                                 uint64_t thread_information, uint32_t thread_information_length,
                                                 emulator_object<uint32_t> return_length);
        NTSTATUS handle_NtOpenThread(const syscall_context&, emulator_object<handle> thread_handle, ACCESS_MASK desired_access,
                                     emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                     emulator_object<CLIENT_ID64> client_id);
        NTSTATUS handle_NtOpenThreadToken(const syscall_context&, handle thread_handle, ACCESS_MASK /*desired_access*/,
                                          BOOLEAN /*open_as_self*/, emulator_object<handle> token_handle);
        NTSTATUS handle_NtOpenThreadTokenEx(const syscall_context& c, handle thread_handle, ACCESS_MASK desired_access,
                                            BOOLEAN open_as_self, ULONG /*handle_attributes*/, emulator_object<handle> token_handle);
        NTSTATUS handle_NtTerminateThread(const syscall_context& c, handle thread_handle, NTSTATUS exit_status);
        NTSTATUS handle_NtDelayExecution(const syscall_context& c, BOOLEAN alertable, emulator_object<LARGE_INTEGER> delay_interval);
        NTSTATUS handle_NtAlertThread(const syscall_context& c, handle thread_handle);
        NTSTATUS handle_NtAlertThreadByThreadId(const syscall_context& c, uint64_t thread_id);
        NTSTATUS handle_NtAlertThreadByThreadIdEx(const syscall_context& c, uint64_t thread_id,
                                                  emulator_object<EMU_RTL_SRWLOCK<EmulatorTraits<Emu64>>> lock);
        NTSTATUS handle_NtWaitForAlertByThreadId(const syscall_context& c, uint64_t, emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtYieldExecution(const syscall_context& c);
        NTSTATUS handle_NtSetThreadExecutionState(const syscall_context& c, ULONG new_flags, emulator_object<ULONG> previous_flags);
        NTSTATUS handle_NtSuspendThread(const syscall_context& c, handle thread_handle, emulator_object<ULONG> previous_suspend_count);
        NTSTATUS handle_NtSuspendProcess(const syscall_context& c, handle process_handle);
        NTSTATUS handle_NtResumeProcess(const syscall_context& c, handle process_handle);
        NTSTATUS handle_NtCreateThreadStateChange(const syscall_context& c, emulator_object<handle> state_change_handle,
                                                  ACCESS_MASK desired_access, uint64_t object_attributes, handle thread_handle,
                                                  uint64_t reserved);
        NTSTATUS handle_NtChangeThreadState(const syscall_context& c, handle state_change_handle, handle thread_handle,
                                            uint32_t state_change_type, uint64_t extended_information, uint64_t extended_information_length,
                                            uint64_t reserved);
        NTSTATUS handle_NtResumeThread(const syscall_context& c, handle thread_handle, emulator_object<ULONG> previous_suspend_count);
        NTSTATUS handle_NtAlertResumeThread(const syscall_context& c, handle thread_handle, emulator_object<ULONG> previous_suspend_count);
        NTSTATUS handle_NtContinue(const syscall_context& c, uint64_t thread_context, BOOLEAN raise_alert);
        NTSTATUS handle_NtContinueEx(const syscall_context& c, uint64_t thread_context, uint64_t continue_argument);
        NTSTATUS handle_NtGetNextThread(const syscall_context& c, handle process_handle, handle thread_handle,
                                        ACCESS_MASK /*desired_access*/, ULONG /*handle_attributes*/, ULONG flags,
                                        emulator_object<handle> new_thread_handle);
        NTSTATUS handle_NtGetContextThread(const syscall_context& c, handle thread_handle, emulator_object<CONTEXT64> thread_context);
        NTSTATUS handle_NtSetContextThread(const syscall_context& c, handle thread_handle, emulator_object<CONTEXT64> thread_context);
        NTSTATUS handle_NtCreateThreadEx(const syscall_context& c, emulator_object<handle> thread_handle, ACCESS_MASK /*desired_access*/,
                                         emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>>
                                         /*object_attributes*/,
                                         handle process_handle, uint64_t start_routine, uint64_t argument, ULONG create_flags,
                                         EmulatorTraits<Emu64>::SIZE_T /*zero_bits*/, EmulatorTraits<Emu64>::SIZE_T stack_size,
                                         EmulatorTraits<Emu64>::SIZE_T maximum_stack_size,
                                         emulator_object<PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>> attribute_list);
        NTSTATUS handle_NtGetCurrentProcessorNumberEx(const syscall_context&, emulator_object<PROCESSOR_NUMBER> processor_number);
        ULONG handle_NtGetCurrentProcessorNumber(const syscall_context& c);
        NTSTATUS handle_NtQueueApcThreadEx2(const syscall_context& c, handle thread_handle, handle reserve_handle, uint32_t apc_flags,
                                            uint64_t apc_routine, uint64_t apc_argument1, uint64_t apc_argument2, uint64_t apc_argument3);
        NTSTATUS handle_NtQueueApcThreadEx(const syscall_context& c, handle thread_handle, handle reserve_handle, uint64_t apc_routine,
                                           uint64_t apc_argument1, uint64_t apc_argument2, uint64_t apc_argument3);
        NTSTATUS handle_NtQueueApcThread(const syscall_context& c, handle thread_handle, uint64_t apc_routine, uint64_t apc_argument1,
                                         uint64_t apc_argument2, uint64_t apc_argument3);
        NTSTATUS handle_NtCallbackReturn(const syscall_context& c, emulator_pointer callback_result, ULONG callback_result_length,
                                         NTSTATUS callback_status);

        // syscalls/timer.cpp:
        NTSTATUS handle_NtQueryTimerResolution(const syscall_context&, emulator_object<ULONG> maximum_time,
                                               emulator_object<ULONG> minimum_time, emulator_object<ULONG> current_time);
        NTSTATUS handle_NtSetTimerResolution(const syscall_context&, ULONG /*desired_resolution*/, BOOLEAN set_resolution,
                                             emulator_object<ULONG> current_resolution);
        NTSTATUS handle_NtCreateTimer2(const syscall_context& c, emulator_object<handle> timer_handle, uint64_t reserved,
                                       uint64_t reserved2, ULONG attributes, ACCESS_MASK desired_access);
        NTSTATUS handle_NtCreateTimer(const syscall_context& c, emulator_object<handle> timer_handle, ACCESS_MASK desired_access,
                                      emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes, ULONG timer_type);
        NTSTATUS handle_NtOpenTimer(const syscall_context& c, emulator_object<handle> timer_handle, ACCESS_MASK desired_access,
                                    emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtSetTimer(const syscall_context& c, handle timer_handle, emulator_object<LARGE_INTEGER> due_time,
                                   uint64_t apc_routine, uint64_t apc_context, BOOLEAN resume_timer, LONG period,
                                   emulator_object<BOOLEAN> previous_state);
        NTSTATUS handle_NtSetTimer2(const syscall_context& c, handle timer_handle, emulator_object<LARGE_INTEGER> due_time,
                                    emulator_object<LARGE_INTEGER> period, uint64_t parameters);
        NTSTATUS handle_NtSetTimerEx(const syscall_context& c, handle timer_handle, uint32_t timer_set_info_class,
                                     uint64_t timer_set_information, ULONG timer_set_information_length);
        NTSTATUS handle_NtCancelTimer(const syscall_context& c, handle timer_handle, emulator_object<BOOLEAN> current_state);
        NTSTATUS handle_NtCancelTimer2(const syscall_context& c, handle timer_handle, uint64_t parameters);
        NTSTATUS handle_NtQueryTimer(const syscall_context& c, handle timer_handle, ULONG information_class, uint64_t information,
                                     ULONG information_length, emulator_object<ULONG> return_length);

        // syscalls/token.cpp:
        NTSTATUS handle_NtImpersonateAnonymousToken(const syscall_context& c, handle thread_handle);
        NTSTATUS
        handle_NtDuplicateToken(const syscall_context&, handle existing_token_handle, ACCESS_MASK /*desired_access*/,
                                emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>>
                                /*object_attributes*/,
                                BOOLEAN effective_only, TOKEN_TYPE type, emulator_object<handle> new_token_handle);
        NTSTATUS handle_NtFilterToken(const syscall_context& c, handle existing_token_handle, ULONG flags, emulator_pointer sids_to_disable,
                                      emulator_pointer privileges_to_delete, emulator_pointer restricted_sids,
                                      emulator_object<handle> new_token_handle);
        NTSTATUS handle_NtQueryInformationToken(const syscall_context& c, handle token_handle,
                                                TOKEN_INFORMATION_CLASS token_information_class, uint64_t token_information,
                                                ULONG token_information_length, emulator_object<ULONG> return_length);
        NTSTATUS handle_NtQuerySecurityAttributesToken(const syscall_context& c, handle token_handle,
                                                       emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> attributes,
                                                       ULONG number_of_attributes, uint64_t buffer, ULONG buffer_length,
                                                       emulator_object<ULONG> return_length);
        NTSTATUS handle_NtAccessCheck(const syscall_context& c, uint64_t security_descriptor, handle client_token,
                                      ACCESS_MASK desired_access, emulator_object<EMU_GENERIC_MAPPING> generic_mapping,
                                      uint64_t privilege_set, emulator_object<ULONG> privilege_set_length,
                                      emulator_object<ACCESS_MASK> granted_access, emulator_object<NTSTATUS> access_status);
        NTSTATUS handle_NtAccessCheckByType(const syscall_context& c, uint64_t security_descriptor, uint64_t principal_self_sid,
                                            handle client_token, ACCESS_MASK desired_access, uint64_t object_type_list,
                                            ULONG object_type_list_length, emulator_object<EMU_GENERIC_MAPPING> generic_mapping,
                                            uint64_t privilege_set, emulator_object<ULONG> privilege_set_length,
                                            emulator_object<ACCESS_MASK> granted_access, emulator_object<NTSTATUS> access_status);
        NTSTATUS handle_NtPrivilegeCheck(const syscall_context& c, handle client_token, emulator_pointer required_privileges,
                                         emulator_object<BOOLEAN> result);
        NTSTATUS handle_NtAdjustPrivilegesToken(const syscall_context& c, handle requested_token, BOOLEAN disable_all_privileges,
                                                emulator_pointer new_state, ULONG buffer_length, emulator_pointer previous_state,
                                                emulator_object<ULONG> return_length);
        NTSTATUS handle_NtSetInformationToken(const syscall_context& c, handle requested_token,
                                              TOKEN_INFORMATION_CLASS token_information_class, uint64_t token_information,
                                              ULONG token_information_length);
        NTSTATUS handle_NtQuerySecurityPolicy();
        NTSTATUS handle_NtFlushInstructionCache(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                                uint64_t region_size);

        // syscalls/license.cpp
        NTSTATUS handle_NtQueryLicenseValue(const syscall_context& c, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name,
                                            emulator_object<uint32_t> type, uint64_t data, uint64_t data_size,
                                            emulator_object<uint32_t> result_data_size);

        // syscalls/user.cpp:
        NTSTATUS handle_NtUserTraceLoggingSendMixedModeTelemetry();
        uint32_t handle_NtUserRegisterWindowMessage(const syscall_context& c,
                                                    emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> message_name);
        uint64_t handle_NtUserGetThreadState(const syscall_context& c, ULONG routine);
        uint64_t handle_NtUserSetThreadState(const syscall_context& c, uint64_t value, uint64_t mask);
        uint64_t completion_NtUserGetThreadState(const syscall_context& c, ULONG routine);
        NTSTATUS handle_NtUserProcessConnect(const syscall_context& c, handle process_handle, ULONG length, emulator_pointer user_connect);
        NTSTATUS handle_NtUserInitializeClientPfnArrays(const syscall_context& c, emulator_pointer apfn_client_a,
                                                        emulator_pointer apfn_client_w, emulator_pointer apfn_client_worker,
                                                        emulator_pointer hmod_user);
        uint64_t handle_NtUserRemoteConnectState(const syscall_context& c);
        hdesk handle_NtUserGetThreadDesktop(const syscall_context& c, ULONG thread_id);
        NTSTATUS handle_NtUserCitSetInfo();
        hdc handle_NtUserGetDCEx(const syscall_context& c, hwnd window, uint64_t clip_region, ULONG flags);
        hdc handle_NtUserGetDC(const syscall_context& c, hwnd window);
        hdc handle_NtUserGetWindowDC(const syscall_context& c, hwnd window);
        hwnd handle_NtUserWindowFromDC(const syscall_context& c, hdc dc);
        uint64_t handle_NtUserGetControlBrush(const syscall_context& c, hwnd window, hdc dc, uint32_t message);
        uint64_t handle_NtUserGetControlColor(const syscall_context& c, hwnd parent, hwnd window, hdc dc, uint32_t message);
        uint64_t completion_NtUserGetControlColor(const syscall_context& c, hwnd parent, hwnd window, hdc dc, uint32_t message);
        uint64_t completion_NtUserGetControlBrush(const syscall_context& c, hwnd window, hdc dc, uint32_t message);
        BOOL completion_NtUserFillWindow(const syscall_context& c, hwnd parent_window, hwnd window, hdc dc, hbrush brush);
        BOOL handle_NtUserFillWindow(const syscall_context& c, hwnd parent_window, hwnd window, hdc dc, hbrush brush);
        BOOL handle_NtUserReleaseDC(const syscall_context& c, hdc dc);
        hwnd handle_NtUserSetCapture(const syscall_context& c, hwnd window);
        BOOL handle_NtUserReleaseCapture(const syscall_context& c);
        BOOL handle_NtUserRegisterRawInputDevices(const syscall_context& c, emulator_pointer devices, uint32_t device_count, uint32_t size);
        uint32_t handle_NtUserGetRegisteredRawInputDevices(const syscall_context& c, emulator_pointer devices,
                                                           emulator_pointer device_count, uint32_t size);
        ULONG handle_NtUserGetRawInputDeviceList(const syscall_context& c, emulator_pointer devices, emulator_pointer device_count,
                                                 uint32_t size);
        ULONG handle_NtUserGetRawInputDeviceInfo(const syscall_context& c, handle device, uint32_t command, emulator_pointer data,
                                                 emulator_pointer size);
        uint32_t handle_NtUserGetRawInputData(const syscall_context& c, emulator_pointer raw_input, uint32_t command, emulator_pointer data,
                                              emulator_object<uint32_t> size_ptr, uint32_t header_size);
        BOOL handle_NtUserDefSetText(const syscall_context& c, hwnd window, emulator_object<LARGE_STRING> text);
        BOOL handle_NtUserGetOemBitmapSize(const syscall_context& c, uint32_t bitmap_id, emulator_pointer size_ptr);
        BOOL handle_NtUserSetWindowState(const syscall_context& c, hwnd window, uint32_t flags);
        BOOL handle_NtUserClearWindowState(const syscall_context& c, hwnd window, uint32_t flags);
        BOOL handle_NtUserDisableProcessWindowsGhosting(const syscall_context& c);
        BOOL handle_NtUserBitBltSysBmp(const syscall_context& c, hdc dc, int x, int y, uint32_t bitmap_index);
        BOOL handle_NtUserGetClientRect(const syscall_context& c, hwnd window, emulator_pointer rect_ptr);
        hdc handle_NtUserBeginPaint(const syscall_context& c, hwnd window, emulator_object<EMU_PAINTSTRUCT> paint_struct);
        BOOL handle_NtUserEndPaint(const syscall_context& c, hwnd window, emulator_object<EMU_PAINTSTRUCT> paint_struct);
        BOOL handle_NtUserGetCursorPos(const syscall_context& c, emulator_pointer point_ptr);
        BOOL handle_NtUserGetCursorInfo(const syscall_context& c, emulator_object<EMU_CURSORINFO> cursor_info);
        BOOL handle_NtUserGetClipCursor(const syscall_context& c, emulator_pointer rect_ptr);
        BOOL handle_NtUserTransformPoint(const syscall_context& c, emulator_pointer point, uint32_t from_dpi, uint32_t to_dpi,
                                         uint32_t flags);
        int32_t handle_NtUserShowCursor(const syscall_context& c, BOOL show);
        NTSTATUS handle_NtUserHideCursorNoCapture();
        uint32_t handle_NtUserGetKeyState(const syscall_context& c, int32_t virtual_key);
        uint32_t handle_NtUserGetAsyncKeyState(const syscall_context& c, int32_t virtual_key);
        BOOL handle_NtUserClipCursor(const syscall_context& c, emulator_pointer rect);
        BOOL handle_NtUserGetWindowCompositionAttribute(const syscall_context& c, hwnd window,
                                                        emulator_object<USER_WINDOWCOMPOSITIONATTRIBDATA> attribute_data);
        BOOL handle_NtUserSetWindowCompositionAttribute(const syscall_context& c, hwnd window,
                                                        emulator_object<USER_WINDOWCOMPOSITIONATTRIBDATA> attribute_data);
        BOOL handle_NtUserSetCursorPos(const syscall_context& c, int32_t x, int32_t y);
        hcursor handle_NtUserSetCursor(const syscall_context& c, hcursor cursor);
        hcursor handle_NtUserGetCursor(const syscall_context& c);
        hicon handle_NtUserCreateEmptyCursorObject(const syscall_context& c);
        BOOL handle_NtUserSetCursorIconData();
        BOOL handle_NtUserSetCursorIconDataEx(const syscall_context& c, hicon icon,
                                              emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> module_name,
                                              emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> resource,
                                              emulator_object<EMU_CURSORDATA> data, int thread_cursor_size);
        BOOL handle_NtUserGetRequiredCursorSizes();
        hicon handle_NtUserFindExistingCursorIcon(const syscall_context& c,
                                                  emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> module_name,
                                                  emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> resource,
                                                  emulator_object<EMU_CURSORFIND> find);
        BOOL handle_NtUserDestroyCursor(const syscall_context& c, hicon icon, DWORD flags);
        hicon handle_NtUserGetCursorFrameInfo(const syscall_context& c, hicon icon, UINT frame, emulator_object<uint32_t> rate_jiffies,
                                              emulator_object<uint32_t> frame_count);
        BOOL handle_NtUserGetIconSize(const syscall_context& c, hicon icon, UINT frame, emulator_object<int> cx, emulator_object<int> cy);
        BOOL handle_NtUserGetIconInfo(const syscall_context& c, hicon icon, emulator_object<EMU_ICONINFO> icon_info,
                                      emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> inst_name,
                                      emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> res_name, emulator_object<uint32_t> bpp,
                                      BOOL internal);
        BOOL handle_NtUserDrawIconEx(const syscall_context& c, hdc dc, int x, int y, hicon icon, int cx, int cy, UINT istep,
                                     uint64_t flicker_brush, UINT di_flags);
        BOOL handle_NtUserMessageBeep();
        uint64_t handle_NtUserFindWindowEx(const syscall_context& c, hwnd parent, hwnd child_after,
                                           emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                           emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> window_name);
        BOOL handle_NtUserMoveWindow(const syscall_context& c, hwnd hwnd, int x, int y, int width, int height, BOOL repaint);
        BOOL completion_NtUserMoveWindow(const syscall_context& c, hwnd hwnd, int x, int y, int width, int height, BOOL repaint);
        uint64_t handle_NtUserGetProcessWindowStation(const syscall_context& c);
        uint64_t handle_NtUserCreateWindowStation(const syscall_context& c,
                                                  emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                  ACCESS_MASK desired_access);
        BOOL handle_NtUserSetProcessWindowStation(const syscall_context& c, handle station);
        BOOL handle_NtUserCloseWindowStation(const syscall_context& c, handle station);
        uint64_t handle_NtUserCreateDesktopEx(const syscall_context& c,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              emulator_pointer device, emulator_pointer devmode, DWORD flags, ACCESS_MASK desired_access,
                                              ULONG heap_size);
        hdesk handle_NtUserOpenInputDesktop(const syscall_context& c, DWORD flags, BOOL inherit, ACCESS_MASK desired_access);
        BOOL handle_NtUserCloseDesktop(const syscall_context& c, handle desktop_handle);
        uint64_t handle_NtUserCallHwnd(const syscall_context& c, hwnd hwnd, uint32_t routine);
        uint64_t handle_NtUserCallHwndLock(const syscall_context& c, hwnd hwnd, uint32_t routine);
        uint64_t handle_NtUserCallHwndParam(const syscall_context& c, hwnd hwnd, uint64_t param, uint32_t code);
        uint64_t handle_NtUserCallHwndParamLock(const syscall_context& c, hwnd hwnd, uint64_t param, uint32_t code);
        uint64_t handle_NtUserCallHwndParamLockSafe(const syscall_context& c, hwnd hwnd, uint64_t param, uint32_t code);
        uint64_t handle_NtUserCallHwndSafe(const syscall_context& c, hwnd hwnd, uint32_t routine);
        uint64_t handle_NtUserCallNoParam(const syscall_context& c, uint32_t routine);
        uint64_t handle_NtUserCallOneParam(const syscall_context& c, uint64_t param, uint32_t routine);
        uint64_t handle_NtUserCallTwoParam(const syscall_context& c, uint64_t param1, uint64_t param2, uint32_t routine);
        uint16_t handle_NtUserRegisterClassExWOW(const syscall_context& c, emulator_object<EMU_WNDCLASSEX> wnd_class_ex,
                                                 emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                                 emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_version,
                                                 emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name, DWORD function_id,
                                                 DWORD flags, emulator_pointer wow);
        BOOL handle_NtUserUnregisterClass(const syscall_context& c, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                          emulator_pointer instance, emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name);
        emulator_pointer handle_NtUserGetClassIcoCur(const syscall_context& c, handle hWnd, int index);
        uint16_t handle_NtUserGetClassInfoEx(const syscall_context& c, hinstance /*instance*/,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                             emulator_object<EMU_WNDCLASSEX> wnd_class_ex, emulator_pointer menu_name, BOOL /*ansi*/);
        int handle_NtUserGetClassName(const syscall_context& c, hwnd win_hwnd, BOOL real,
                                      emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name);
        uint64_t handle_NtUserSetWindowsHookEx(const syscall_context& c, hinstance instance,
                                               emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> module, DWORD thread_id, int hook_id,
                                               pointer proc, BOOL ansi);
        uint64_t handle_NtUserSetWindowsHookAW(const syscall_context& c, int hook_id, pointer proc, BOOL ansi);
        BOOL handle_NtUserUnhookWindowsHookEx(const syscall_context& c, uint64_t hook);
        BOOL handle_NtUserUnhookWindowsHook(const syscall_context& c, int hook_id, pointer proc);
        lresult handle_NtUserCallNextHookEx(const syscall_context& c, int code, wparam w_param, lparam l_param, BOOL ansi);
        lresult completion_NtUserCallNextHookEx(const syscall_context& c, int code, wparam w_param, lparam l_param, BOOL ansi);
        BOOL handle_NtUserCallMsgFilter(const syscall_context& c, emulator_object<msg> message, int code);
        BOOL completion_NtUserCallMsgFilter(const syscall_context& c, emulator_object<msg> message, int code);

        hwnd handle_NtUserCreateWindowEx(const syscall_context& c, DWORD ex_style, emulator_object<LARGE_STRING> class_name,
                                         emulator_object<LARGE_STRING> cls_version, emulator_object<LARGE_STRING> window_name, DWORD style,
                                         int x, int y, int width, int height, hwnd parent, hmenu menu, hinstance instance, pointer l_param,
                                         DWORD flags, pointer acbi_buffer);
        hwnd completion_NtUserCreateWindowEx(const syscall_context& c, DWORD ex_style, emulator_object<LARGE_STRING> class_name,
                                             emulator_object<LARGE_STRING> cls_version, emulator_object<LARGE_STRING> window_name,
                                             DWORD style, int x, int y, int width, int height, hwnd parent, hmenu menu, hinstance instance,
                                             pointer l_param, DWORD flags, pointer acbi_buffer);
        BOOL handle_NtUserDestroyWindow(const syscall_context& c, hwnd window);
        BOOL completion_NtUserDestroyWindow(const syscall_context& c, hwnd window);
        BOOL handle_NtUserSetProp(const syscall_context& c, hwnd window, uint16_t atom, uint64_t data);
        BOOL handle_NtUserSetProp2(const syscall_context& c, hwnd window, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> str,
                                   uint64_t data);
        uint64_t handle_NtUserGetProp(const syscall_context& c, hwnd window, uint16_t atom);
        uint64_t handle_NtUserGetProp2(const syscall_context& c, hwnd window, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> str);
        uint64_t handle_NtUserRemoveProp(const syscall_context& c, hwnd window, uint16_t atom);
        BOOL handle_NtUserChangeWindowMessageFilterEx();
        BOOL handle_NtUserChangeWindowMessageFilter();
        BOOL handle_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
        BOOL completion_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
        uint64_t handle_NtUserMessageCall(const syscall_context& c, hwnd hwnd, UINT msg, uint64_t w_param, uint64_t l_param,
                                          uint64_t result_info, DWORD type, BOOL ansi);
        uint64_t completion_NtUserMessageCall(const syscall_context& c, hwnd hwnd, UINT msg, uint64_t w_param, uint64_t l_param,
                                              uint64_t result_info, DWORD type, BOOL ansi);
        BOOL handle_NtUserGetComboBoxInfo(const syscall_context& c, hwnd combo_box, emulator_pointer combo_box_info);
        BOOL completion_NtUserGetComboBoxInfo(const syscall_context& c, hwnd combo_box, emulator_pointer combo_box_info);
        uint64_t handle_NtUserDispatchMessage(const syscall_context& c, emulator_object<msg> message);
        BOOL handle_NtUserTranslateMessage(const syscall_context& c, emulator_object<msg> message, UINT flags);
        BOOL handle_NtUserGetMessage(const syscall_context& c, emulator_object<msg> message, hwnd hwnd, UINT msg_filter_min,
                                     UINT msg_filter_max);
        DWORD handle_NtUserGetMessagePos(const syscall_context& c);
        BOOL handle_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd hwnd, UINT msg_filter_min,
                                      UINT msg_filter_max, UINT remove_message);
        DWORD handle_NtUserWaitForInputIdle(const syscall_context& c, uint32_t process_id, DWORD timeout, BOOL shared_wow);
        BOOL handle_NtUserWaitMessage(const syscall_context& c);
        BOOL handle_NtUserReplyMessage(const syscall_context& c, uint64_t result);
        BOOL completion_NtUserGetMessage(const syscall_context& c, emulator_object<msg> message, hwnd hwnd, UINT msg_filter_min,
                                         UINT msg_filter_max);
        BOOL completion_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd hwnd, UINT msg_filter_min,
                                          UINT msg_filter_max, UINT remove_message);
        BOOL completion_NtUserWaitMessage(const syscall_context& c);
        BOOL handle_NtUserInvalidateRect(const syscall_context& c, hwnd hwnd, emulator_object<RECT> rect, BOOL erase);
        BOOL handle_NtUserValidateRect(const syscall_context& c, hwnd hwnd, emulator_object<RECT> rect);
        BOOL handle_NtUserLockWindowUpdate(const syscall_context& c, hwnd window);
        BOOL handle_NtUserGetUpdateRect(const syscall_context& c, hwnd hwnd, emulator_object<RECT> rect, BOOL erase);
        int32_t handle_NtUserGetUpdateRgn(const syscall_context& c, hwnd hwnd, handle region, BOOL erase);
        BOOL handle_NtUserUpdateWindow(const syscall_context& c, hwnd hwnd);
        BOOL completion_NtUserUpdateWindow(const syscall_context& c, hwnd hwnd);
        int32_t handle_NtUserGetKeyNameText(const syscall_context& c, int32_t l_param, emulator_pointer buffer, int32_t character_count);
        BOOL handle_NtUserPostMessage(const syscall_context& c, hwnd hwnd, UINT msg, uint64_t wParam, uint64_t lParam);
        BOOL handle_NtUserPostThreadMessage(const syscall_context& c, DWORD id_thread, UINT msg, uint64_t wParam, uint64_t lParam);
        BOOL handle_NtUserPostQuitMessage(const syscall_context& c, int exit_code);
        ULONG handle_NtUserGetKeyboardType();
        NTSTATUS handle_NtUserEnumDisplayDevices(const syscall_context& c,
                                                 emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> str_device, DWORD dev_num,
                                                 emulator_object<EMU_DISPLAY_DEVICEW> display_device, DWORD flags);
        NTSTATUS handle_NtUserEnumDisplaySettings(const syscall_context& c,
                                                  emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> device_name, DWORD mode_num,
                                                  emulator_object<EMU_DEVMODEW> dev_mode, DWORD flags);
        LONG handle_NtUserChangeDisplaySettings(const syscall_context& c,
                                                emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> device_name,
                                                emulator_object<EMU_DEVMODEW> dev_mode, hwnd window, DWORD flags, uint64_t param);
        NTSTATUS handle_NtUserBuildHwndList(const syscall_context& c, hdesk desktop, hwnd hwnd_next, BOOL children, BOOL remove_immersive,
                                            DWORD thread_id, UINT hwnd_max, emulator_pointer hwnd_list, emulator_object<UINT> hwnd_needed);
        BOOL handle_NtUserEnumDisplayMonitors(const syscall_context& c, hdc hdc_in, uint64_t clip_rect_ptr, uint64_t callback,
                                              uint64_t param);
        NTSTATUS handle_NtGdiGetCurrentDpiInfo(const syscall_context& c, handle monitor, emulator_object<EMU_DPI_INFORMATION> info);
        BOOL handle_NtUserGetDpiForMonitor(const syscall_context& c, handle monitor, uint32_t dpi_type, emulator_object<uint32_t> dpi_x,
                                           emulator_object<uint32_t> dpi_y);
        BOOL completion_NtUserEnumDisplayMonitors(const syscall_context& c, hdc hdc_in, uint64_t clip_rect_ptr, uint64_t callback,
                                                  uint64_t param);
        BOOL handle_NtUserInheritWindowMonitor(const syscall_context& c, hwnd hwnd_tgt, hwnd hwnd_inherit);
        BOOL handle_NtUserGetHDevName(const syscall_context& c, handle hdev, emulator_pointer device_name);
        emulator_pointer handle_NtUserMapDesktopObject(const syscall_context& c, handle handle);
        BOOL handle_NtUserTransformRect(const syscall_context& c, emulator_object<RECT> rect, hwnd hwnd, uint32_t type, uint64_t unknown);
        hwnd handle_NtUserSetParent(const syscall_context& c, hwnd hwnd_child, hwnd hwnd_new_parent);
        BOOL handle_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy,
                                       UINT flags);
        BOOL completion_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy,
                                           UINT flags);
        uint64_t handle_NtUserBeginDeferWindowPos(const syscall_context& c, int count);
        uint64_t handle_NtUserDeferWindowPosAndBand(const syscall_context& c, uint64_t batch_handle, hwnd window, hwnd window_insert_after,
                                                    int x, int y, int width, int height, UINT flags, uint32_t band, BOOL use_band);
        BOOL handle_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
        BOOL completion_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
        BOOL handle_NtUserSetForegroundWindow(const syscall_context& c, hwnd hwnd);
        BOOL completion_NtUserSetForegroundWindow(const syscall_context& c);
        hwnd handle_NtUserGetForegroundWindow(const syscall_context& c);
        hwnd handle_NtUserSetFocus(const syscall_context& c, hwnd hwnd);
        hwnd completion_NtUserSetFocus(const syscall_context& c, hwnd hwnd);
        BOOL handle_NtUserZapActiveAndFocus(const syscall_context& c);
        emulator_pointer handle_NtUserSetWindowLongPtr(const syscall_context& c, handle hWnd, int nIndex, emulator_pointer dwNewLong,
                                                       BOOL Ansi);
        emulator_pointer completion_NtUserSetWindowLongPtr(const syscall_context& c, handle hWnd, int nIndex, emulator_pointer dwNewLong,
                                                           BOOL Ansi);
        emulator_pointer handle_NtUserSetClassLongPtr(const syscall_context& c, handle hWnd, int nIndex, emulator_pointer dwNewLong,
                                                      BOOL Ansi);
        uint16_t handle_NtUserSetWindowWord(const syscall_context& c, handle window, int index, uint16_t value);
        uint32_t handle_NtUserSetWindowLong(const syscall_context& c, handle hWnd, int nIndex, uint32_t dwNewLong, BOOL Ansi);
        uint32_t completion_NtUserSetWindowLong(const syscall_context& c, handle hWnd, int nIndex, uint32_t dwNewLong, BOOL Ansi);
        uint64_t handle_NtUserGetAncestor(const syscall_context& c, hwnd child_hwnd, UINT flags);
        BOOL handle_NtUserIsTopLevelWindow(const syscall_context& c, hwnd window);
        BOOL handle_NtUserRedrawWindow(const syscall_context& c, hwnd hwnd, emulator_object<RECT> update_rect, uint64_t update_rgn,
                                       UINT flags);
        NTSTATUS handle_NtUserGetCPD();
        BOOL handle_NtUserSetWindowFNID(const syscall_context& c, hwnd hwnd, WORD fnid);
        BOOL handle_NtUserSetDialogPointer(const syscall_context& c, hwnd hwnd, emulator_pointer ptr);
        BOOL handle_NtUserSetDialogSystemMenu(const syscall_context& c, hwnd hwnd);
        BOOL handle_NtUserSetSysMenu(const syscall_context& c, hwnd hwnd);
        BOOL handle_NtUserSetSystemMenu(const syscall_context& c, hwnd hwnd, hmenu menu);
        BOOL handle_NtUserSetMsgBox(const syscall_context& c, hwnd hwnd);
        BOOL handle_NtUserEnableWindow(const syscall_context& c, hwnd hwnd, BOOL enable);
        BOOL handle_NtUserDeleteMenu(const syscall_context& c, uint64_t menu, UINT position, UINT flags);
        uint64_t handle_NtUserGetSystemMenu(const syscall_context& c, hwnd hwnd, BOOL revert);
        BOOL handle_NtUserAllowSetForegroundWindow();
        ULONG handle_NtUserGetAtomName(const syscall_context& c, RTL_ATOM atom,
                                       emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> atom_name);
        NTSTATUS handle_NtUserGetDisplayConfigBufferSizes(const syscall_context& c, UINT32 flags,
                                                          emulator_object<UINT32> num_path_array_elements);
        NTSTATUS handle_NtUserQueryDisplayConfig(const syscall_context& c, UINT32 flags, emulator_object<UINT32> num_path_array_elements,
                                                 emulator_pointer path_array, emulator_object<UINT32> current_topology_id,
                                                 emulator_pointer reserved);
        NTSTATUS handle_NtUserDisplayConfigGetDeviceInfo(const syscall_context& c, emulator_pointer packet);
        uint64_t handle_NtUserInitThreadCoreMessagingIocp2(const syscall_context& c, handle window_handle,
                                                           emulator_object<uint32_t> completion_queue_index);
        BOOL handle_NtUserDrainThreadCoreMessagingCompletions2();
        uint64_t handle_NtUserScheduleDispatchNotification(const syscall_context& c, hwnd hwnd);
        uint64_t handle_NtUserSetTimer(const syscall_context& c, hwnd hwnd, uint64_t timer_id, uint32_t elapsed_ms, uint64_t timer_proc);
        uint64_t handle_NtUserSetSystemTimer(const syscall_context& c, hwnd hwnd, uint64_t timer_id, uint32_t elapsed_ms);
        BOOL handle_NtUserKillTimer(const syscall_context& c, hwnd hwnd, uint64_t timer_id);
        BOOL handle_NtUserValidateTimerCallback(const syscall_context& c, uint64_t timer_proc);
        uint32_t handle_NtUserGetQueueStatusReadonly(const syscall_context& c, UINT flags);
        uint32_t handle_NtUserGetQueueStatus(const syscall_context& c, UINT flags);
        BOOL handle_NtUserThreadMessageQueueAttached(const syscall_context& c, DWORD thread_id);
        uint64_t handle_NtUserCreateAcceleratorTable(const syscall_context& c, emulator_pointer entries, int32_t entry_count);
        BOOL handle_NtUserDestroyAcceleratorTable(const syscall_context& c, handle accelerator_table);
        int32_t handle_NtUserCopyAcceleratorTable();
        int32_t handle_NtUserTranslateAccelerator();
        hmenu handle_NtUserCreateMenu(const syscall_context& c);
        BOOL handle_NtUserThunkedMenuItemInfo(const syscall_context& c, hmenu menu, UINT position, BOOL by_position, BOOL insert,
                                              emulator_object<EMU_MENUITEMINFO> item_info,
                                              emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> item_text);
        hmenu handle_NtUserCreatePopupMenu(const syscall_context& c);
        BOOL handle_NtUserSetMenu(const syscall_context& c, hwnd hwnd, hmenu menu, BOOL redraw);
        BOOL handle_NtUserSetMenuDefaultItem(const syscall_context& c, hmenu menu, UINT item, UINT by_position);
        BOOL handle_NtUserEndMenu();
        BOOL handle_NtUserRemoveMenu(const syscall_context& c, hmenu menu, UINT position, UINT flags);
        BOOL handle_NtUserDestroyMenu(const syscall_context& c, hmenu menu);
        BOOL handle_NtUserDrawMenuBar(const syscall_context& c, hwnd hwnd);
        int32_t handle_NtUserEnableMenuItem(const syscall_context& c, hmenu menu, UINT item, UINT enable);
        int32_t handle_NtUserCheckMenuItem(const syscall_context& c, hmenu menu, UINT item, UINT check);
        BOOL handle_NtUserCreateCaret();
        BOOL handle_NtUserDestroyCaret();
        BOOL handle_NtUserGetCaretPos(const syscall_context& c, emulator_object<POINT> point);
        BOOL handle_NtUserSetCaretPos();
        BOOL handle_NtUserShowCaret();
        BOOL handle_NtUserHideCaret();
        BOOL handle_NtUserGetObjectInformation(const syscall_context& c, handle object, int index, emulator_pointer information,
                                               DWORD length, emulator_object<DWORD> needed);
        BOOL handle_NtUserGetWindowDisplayAffinity(const syscall_context& c, hwnd window, emulator_object<DWORD> affinity);
        BOOL handle_NtUserShowOwnedPopups(const syscall_context& c, hwnd owner, BOOL show);
        BOOL handle_NtUserGetCurrentInputMessageSource(const syscall_context& c, emulator_pointer source);
        uint64_t handle_NtUserQueryWindow(const syscall_context& c, hwnd window_handle, uint32_t query_type);
        int handle_NtUserSetScrollInfo();
        BOOL handle_NtUserIsTouchWindow();
        uint64_t handle_NtUserGetTopLevelWindow(const syscall_context& c, hwnd window);
        BOOL handle_NtUserGetWindowPlacement(const syscall_context& c, hwnd window_handle, emulator_pointer placement_address);
        BOOL handle_NtUserGetTitleBarInfo(const syscall_context& c, hwnd window_handle, emulator_pointer info_address);
        BOOL handle_NtUserTrackMouseEvent();
        BOOL handle_NtUserSetWindowRgn();
        BOOL handle_NtUserAlterWindowStyle();
        BOOL handle_NtUserSetActiveWindow();
        NTSTATUS handle_NtUserSelectPalette();
        BOOL handle_NtUserSwapMouseButton();
        hwnd handle_NtUserWindowFromPoint(const syscall_context& c, int32_t x, int32_t y);
        hwnd handle_NtUserChildWindowFromPointEx(const syscall_context& c, hwnd parent, uint64_t point, uint32_t flags);
        BOOL handle_NtUserGetKeyboardState(const syscall_context& c, emulator_pointer key_state);
        uint32_t handle_NtUserGetDoubleClickTime();
        uint32_t handle_NtUserGetCaretBlinkTime(const syscall_context& c);
        BOOL handle_NtUserSetCaretBlinkTime(const syscall_context& c, uint32_t milliseconds);
        BOOL handle_NtUserFlashWindowEx();
        BOOL handle_NtUserModifyWindowTouchCapability();
        BOOL handle_NtUserEnableMouseInPointer(const syscall_context&, BOOL enable);
        uint32_t handle_NtUserGetClipboardSequenceNumber(const syscall_context& c);
        BOOL handle_NtUserOpenClipboard(const syscall_context& c, hwnd window, emulator_object<BOOL> emptied);
        BOOL handle_NtUserCloseClipboard(const syscall_context& c);
        BOOL completion_NtUserCloseClipboard(const syscall_context& c);
        BOOL handle_NtUserEmptyClipboard(const syscall_context& c);
        BOOL completion_NtUserEmptyClipboard(const syscall_context& c);
        BOOL handle_NtUserAddClipboardFormatListener(const syscall_context& c, hwnd window);
        BOOL handle_NtUserRemoveClipboardFormatListener(const syscall_context& c, hwnd window);
        uint64_t handle_NtUserGetClipboardData(const syscall_context& c, uint32_t format, emulator_object<GETCLIPBDATA> request);
        uint64_t completion_NtUserGetClipboardData(const syscall_context& c, uint32_t format, emulator_object<GETCLIPBDATA> request);
        uint64_t handle_NtUserConvertMemHandle(const syscall_context& c, emulator_pointer data, uint32_t size);
        NTSTATUS handle_NtUserCreateLocalMemHandle(const syscall_context& c, uint64_t handle, emulator_pointer buffer, uint32_t size,
                                                   emulator_object<uint32_t> needed);
        BOOL handle_NtUserSetClipboardData(const syscall_context& c, uint32_t format, uint64_t data, emulator_object<SETCLIPBDATA> request);
        BOOL handle_NtUserIsClipboardFormatAvailable(const syscall_context& c, uint32_t format);
        int32_t handle_NtUserCountClipboardFormats(const syscall_context& c);
        uint32_t handle_NtUserEnumClipboardFormats(const syscall_context& c, uint32_t format);
        int32_t handle_NtUserGetPriorityClipboardFormat(const syscall_context& c, emulator_pointer formats, int32_t count);
        int32_t handle_NtUserGetClipboardFormatName(const syscall_context& c, uint32_t format, emulator_pointer buffer, int32_t max_count);
        hwnd handle_NtUserGetClipboardOwner(const syscall_context& c);
        hwnd handle_NtUserGetClipboardViewer(const syscall_context& c);
        hwnd handle_NtUserSetClipboardViewer(const syscall_context& c, hwnd window);
        hwnd completion_NtUserSetClipboardViewer(const syscall_context& c, hwnd window);
        BOOL handle_NtUserChangeClipboardChain(const syscall_context& c, hwnd window, hwnd next);
        hwnd handle_NtUserGetOpenClipboardWindow(const syscall_context& c);
        BOOL handle_NtUserGetUpdatedClipboardFormats(const syscall_context& c, emulator_pointer formats, uint32_t count,
                                                     emulator_object<uint32_t> returned);
        uint64_t handle_NtUserGetProcessDpiAwarenessContext();
        BOOL handle_NtUserSetProcessDpiAwarenessContext();
        uint32_t handle_NtUserSendInput(const syscall_context& c, uint32_t input_count, emulator_pointer inputs, int32_t input_size);
        uint32_t handle_NtUserMapVirtualKeyEx(const syscall_context& c, uint32_t code, uint32_t map_type, uint32_t keyboard_id,
                                              uint64_t keyboard_layout);
        int32_t handle_NtUserToUnicodeEx(const syscall_context& c, uint32_t virtual_key, uint32_t scan_code, emulator_pointer key_state,
                                         emulator_pointer buffer, int32_t buffer_size, uint32_t flags, uint64_t keyboard_layout);
        uint64_t handle_NtUserSetKeyboardState();
        uint64_t handle_NtUserAttachThreadInput();
        BOOL handle_NtUserRegisterTouchHitTestingWindow();
        BOOL handle_NtUserRegisterPointerDeviceNotifications(const syscall_context& c, hwnd window, BOOL notify_range);
        BOOL handle_NtUserGetGUIThreadInfo(const syscall_context& c, uint32_t thread_id, emulator_pointer info);
        BOOL handle_NtUserSetWinEventHook();
        BOOL handle_NtUserUnhookWinEvent();
        uint64_t handle_NtUserQueryInputContext(const syscall_context& c, uint64_t input_context, uint32_t query_type);
        BOOL handle_NtUserDisableThreadIme();
        BOOL handle_NtUserGetPointerDevices();
        BOOL handle_NtUserHwndQueryRedirectionInfo(const syscall_context& c, hwnd window, uint32_t flags, emulator_pointer info_pointer,
                                                   emulator_pointer size_pointer);
        BOOL handle_NtUserEnableNonClientDpiScaling();
        BOOL handle_NtUserSetImeHotKey();
        int16_t handle_NtUserVkKeyScanEx();
        BOOL handle_NtUserSetLayeredWindowAttributes();
        BOOL handle_NtUserGetLayeredWindowAttributes();
        BOOL handle_NtUserSetWindowFeedbackSetting();
        BOOL handle_NtUserSetGestureConfig(const syscall_context& c, hwnd window, DWORD reserved, DWORD count, emulator_pointer configs,
                                           DWORD size);
        BOOL handle_NtUserUpdateLayeredWindow(const syscall_context& c, hwnd window, hdc destination_dc, emulator_object<POINT> destination,
                                              emulator_object<SIZE> size, hdc source_dc, emulator_object<POINT> source, COLORREF color_key,
                                              emulator_pointer blend, DWORD flags, emulator_pointer dirty_rect);
        BOOL handle_NtUserUpdateClientRect(const syscall_context& c, hwnd window);
        int32_t handle_NtUserScrollWindowEx();
        BOOL handle_NtUserRedrawFrame(const syscall_context& c, hwnd window);
        BOOL handle_NtUserThunkedMenuInfo(const syscall_context& c, hmenu menu, emulator_pointer menu_info);
        BOOL handle_NtUserShowScrollBar();
        BOOL handle_NtUserSetWindowPlacement(const syscall_context& c, hwnd window, emulator_pointer placement);
        BOOL handle_NtUserIsChildWindowDpiMessageEnabled();
        DWORD handle_NtUserGetWindowContextHelpId(const syscall_context& c, hwnd window);
        BOOL handle_NtUserSetWindowContextHelpId(const syscall_context& c, hwnd window, DWORD context_help_id);

        // syscalls/gdi.cpp:
        NTSTATUS handle_NtDxgkIsFeatureEnabled(const syscall_context& c, emulator_object<EMU_D3DKMT_ISFEATUREENABLED> query);
        NTSTATUS handle_NtGdiInit(const syscall_context& c);
        NTSTATUS handle_NtGdiInit2(const syscall_context& c);
        uint32_t handle_NtGdiGetDeviceCaps(const syscall_context& c, hdc dc, uint32_t index);
        uint32_t handle_NtGdiGetDeviceCapsAll(const syscall_context& c, hdc dc, emulator_pointer caps);
        COLORREF handle_NtGdiGetNearestColor(const syscall_context& c, hdc dc, COLORREF color);
        uint32_t handle_NtGdiSetBoundsRect(const syscall_context& c, hdc dc, emulator_pointer rect, uint32_t flags);
        uint32_t handle_NtGdiGetBoundsRect(const syscall_context& c, hdc dc, emulator_pointer rect, uint32_t flags);
        uint32_t handle_NtGdiComputeXformCoefficients(const syscall_context& c, hdc dc);
        BOOL handle_NtGdiFlush(const syscall_context& c);
        BOOL handle_NtGdiBeginGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, uint32_t device);
        BOOL handle_NtGdiEndGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, emulator_pointer output, uint32_t device);
        uint64_t handle_NtGdiCreateSolidBrush(const syscall_context& c, uint32_t color, uint64_t unused);
        uint64_t handle_NtGdiCreatePatternBrushInternal(const syscall_context& c, handle bitmap, uint32_t unused);
        uint64_t handle_NtGdiCreatePen(const syscall_context& c, uint32_t style, uint32_t width, uint32_t color);
        uint64_t handle_NtGdiCreatePaletteInternal(const syscall_context& c, emulator_pointer log_palette, uint32_t entry_count);
        uint64_t handle_NtGdiCreateHalftonePalette(const syscall_context& c);
        LONG handle_NtGdiDoPalette(const syscall_context& c, handle object, uint16_t start, uint16_t count, emulator_pointer entries,
                                   uint32_t function, BOOL inbound);
        uint32_t handle_NtGdiGetNearestPaletteIndex(const syscall_context& c, handle palette, COLORREF color);
        uint64_t handle_NtGdiCreateCompatibleDC(const syscall_context& c, hdc dc);
        DWORD handle_NtUserGetGuiResources(const syscall_context& c, handle process, DWORD flags);
        int32_t handle_NtGdiSaveDC(const syscall_context& c, hdc dc);
        BOOL handle_NtGdiRestoreDC(const syscall_context& c, hdc dc, int32_t saved_dc);
        uint64_t handle_NtGdiAddFontMemResourceEx(const syscall_context& c, emulator_pointer buffer, uint32_t buffer_size,
                                                  emulator_pointer design_vector, uint32_t design_vector_size,
                                                  emulator_object<uint32_t> num_fonts);
        BOOL handle_NtGdiRemoveFontMemResourceEx(const syscall_context& c, uint64_t font_handle);
        uint64_t handle_NtGdiCreateCompatibleBitmap(const syscall_context& c, hdc dc, uint32_t width, uint32_t height);
        uint64_t handle_NtGdiCreateBitmap(const syscall_context& c, uint32_t width, uint32_t height, uint32_t planes, uint32_t bits_pixel,
                                          emulator_pointer bits);
        int32_t handle_NtGdiGetBitmapBits(const syscall_context& c, handle bitmap, int32_t count, emulator_pointer bits);
        int32_t handle_NtGdiSetBitmapBits(const syscall_context& c, handle bitmap, uint32_t count, emulator_pointer bits);
        BOOL handle_NtGdiGetBitmapDimension(const syscall_context& c, handle bitmap, emulator_pointer size);
        BOOL handle_NtGdiSetBitmapDimension(const syscall_context& c, handle bitmap, int32_t width, int32_t height,
                                            emulator_pointer previous);
        uint64_t handle_NtGdiCreateDIBSection(const syscall_context& c, hdc dc, uint64_t section_app, uint32_t offset,
                                              emulator_pointer info, uint32_t usage, uint32_t header_size, uint32_t flags,
                                              uint64_t color_space, emulator_object<emulator_pointer> bits);
        uint64_t handle_NtGdiCreateDIBitmapInternal(const syscall_context& c, hdc dc, int32_t width, int32_t height, uint32_t init,
                                                    emulator_pointer bits, emulator_pointer info, uint32_t usage, uint32_t max_info,
                                                    uint32_t max_bits, uint32_t flags, uint64_t color_transform);
        int handle_NtGdiSetDIBitsToDeviceInternal(const syscall_context& c, hdc dc, int x_dest, int y_dest, uint32_t width, uint32_t height,
                                                  int x_src, int y_src, uint32_t start_scan, uint32_t scan_lines, emulator_pointer bits,
                                                  emulator_pointer info, uint32_t color_use, uint32_t max_bits, uint32_t max_info,
                                                  uint32_t transform_coordinates, uint64_t color_transform);
        int handle_NtGdiGetDIBitsInternal(const syscall_context& c, hdc dc, handle bitmap, uint32_t start_scan, uint32_t scan_lines,
                                          emulator_pointer bits, emulator_pointer info, uint32_t usage, uint32_t max_bits,
                                          uint32_t max_info);
        int handle_NtGdiStretchDIBitsInternal(const syscall_context& c, hdc dc, int x_dst, int y_dst, int dst_width, int dst_height,
                                              int x_src, int y_src, int src_width, int src_height, emulator_pointer bits,
                                              emulator_pointer info, uint32_t usage, uint32_t rop, uint32_t max_info, uint32_t max_bits,
                                              uint64_t color_transform);
        uint32_t handle_NtGdiDeleteObjectApp(const syscall_context& c, uint32_t handle_value);
        uint64_t handle_NtGdiSelectBitmap(const syscall_context& c, hdc dc, handle bitmap);
        uint64_t handle_NtGdiSelectFont(const syscall_context& c, hdc dc, uint64_t font);
        BOOL handle_NtGdiFillRgn(const syscall_context& c, hdc dc, handle region, hbrush brush);
        hdc handle_NtGdiGetDCforBitmap(const syscall_context& c, handle bitmap);
        BOOL handle_NtGdiGetDCDword(const syscall_context& c, hdc dc, uint32_t index, emulator_pointer result);
        BOOL handle_NtGdiGetDCPoint(const syscall_context& c, hdc dc, uint32_t index, emulator_pointer result);
        BOOL handle_NtGdiGetAndSetDCDword(const syscall_context& c, hdc dc, uint32_t method, uint32_t value, emulator_pointer result);
        BOOL handle_NtGdiGetTransform(const syscall_context& c, hdc dc, uint32_t transform, emulator_pointer result);
        BOOL handle_NtGdiTransformPoints(const syscall_context& c, hdc dc, emulator_pointer source, emulator_pointer destination,
                                         int32_t count, uint32_t mode);
        BOOL handle_NtGdiScaleWindowExtEx(const syscall_context& c, hdc dc, int32_t x_numerator, int32_t x_denominator, int32_t y_numerator,
                                          int32_t y_denominator, emulator_pointer previous_extent);
        BOOL handle_NtGdiScaleViewportExtEx(const syscall_context& c, hdc dc, int32_t x_numerator, int32_t x_denominator,
                                            int32_t y_numerator, int32_t y_denominator, emulator_pointer previous_extent);
        BOOL handle_NtGdiSetBrushOrg(const syscall_context& c, hdc dc, int x, int y, emulator_pointer prev);
        uint64_t handle_NtGdiHfontCreate(const syscall_context& c, emulator_pointer logfont, uint32_t angle);
        uint32_t handle_NtGdiExtGetObjectW(const syscall_context& c, uint32_t handle_value, uint32_t size, emulator_pointer buffer);
        BOOL handle_NtGdiEnumFonts(const syscall_context& c, hdc dc, ULONG type, ULONG win32_compat, ULONG face_name_len,
                                   emulator_pointer face_name, ULONG charset, emulator_pointer count, emulator_pointer buffer);
        uint32_t handle_NtGdiGetTextCharsetInfo(const syscall_context& c, hdc dc, emulator_pointer sig, uint32_t flags);
        uint32_t handle_NtGdiQueryFontAssocInfo(const syscall_context& c, hdc dc);
        uint32_t handle_NtGdiGetPublicFontTableChangeCookie();
        int32_t handle_NtGdiAddFontResourceW(const syscall_context& c, emulator_pointer files, uint32_t character_count,
                                             uint32_t file_count, uint32_t flags, uint32_t thread_id, emulator_pointer design_vector);
        uint32_t handle_NtGdiGetTextMetricsW(const syscall_context& c, hdc dc, emulator_pointer ptm, uint32_t cj);
        int32_t handle_NtGdiGetTextFaceW(const syscall_context& c, hdc dc, int32_t count, emulator_pointer face_name, BOOL alias_name);
        uint32_t handle_NtGdiGetKerningPairs(const syscall_context& c, hdc dc, uint32_t pair_count, emulator_pointer pairs);
        uint32_t handle_NtGdiGetGlyphOutline(const syscall_context& c, hdc dc, UINT character, UINT format, emulator_pointer glyph_metrics,
                                             DWORD buffer_size, emulator_pointer buffer, emulator_pointer mat2);
        uint32_t handle_NtGdiGetOutlineTextMetricsInternalW(const syscall_context& c, hdc dc, uint32_t cj_copy, emulator_pointer metrics,
                                                            emulator_pointer unknown);
        BOOL handle_NtGdiGetTextExtent(const syscall_context& c, hdc dc, emulator_pointer text, int32_t char_count, emulator_pointer size,
                                       ULONG flags);
        BOOL handle_NtGdiGetTextExtentExW(const syscall_context& c, hdc dc, emulator_pointer text, ULONG char_count, ULONG max_extent,
                                          emulator_object<ULONG> fit, emulator_pointer extents, emulator_pointer size, ULONG flags);
        BOOL handle_NtGdiGetCharWidthW(const syscall_context& c, hdc dc, UINT first_char, UINT char_count, emulator_pointer chars,
                                       UINT flags, emulator_pointer buffer);
        BOOL handle_NtGdiGetCharABCWidthsW(const syscall_context& c, hdc dc, UINT first_char, UINT char_count, emulator_pointer chars,
                                           UINT flags, emulator_pointer buffer);
        NTSTATUS handle_NtGdiExtCreateRegion();
        BOOL handle_NtGdiTransparentBlt(const syscall_context& c, hdc dst_dc, int x_dst, int y_dst, int dst_width, int dst_height,
                                        hdc src_dc, int x_src, int y_src, int src_width, int src_height, COLORREF transparent_color);
        BOOL handle_NtGdiAlphaBlend(const syscall_context& c, hdc dst_dc, LONG x_dst, LONG y_dst, LONG dst_width, LONG dst_height,
                                    hdc src_dc, LONG x_src, LONG y_src, LONG src_width, LONG src_height, DWORD blend_function,
                                    handle color_transform);
        uint64_t handle_NtGdiCreateRectRgn(const syscall_context& c, LONG x_left, LONG y_top, LONG x_right, LONG y_bottom);
        BOOL handle_NtGdiEqualRgn(const syscall_context& c, handle first_region, handle second_region);
        int32_t handle_NtGdiCombineRgn(const syscall_context& c, handle destination, handle first_source, handle second_source,
                                       int32_t mode);
        int32_t handle_NtGdiGetRandomRgn(const syscall_context& c, hdc dc, uint64_t region, LONG index);
        int32_t handle_NtGdiGetRgnBox(const syscall_context& c, handle region, emulator_pointer output);
        uint32_t handle_NtGdiGetRegionData(const syscall_context& c, handle hrgn, ULONG buffer_size, emulator_pointer region_data);
        int32_t handle_NtGdiGetAppClipBox(const syscall_context& c, hdc dc, emulator_object<RECT> rect);
        int32_t handle_NtGdiExcludeClipRect(const syscall_context& c, hdc dc, LONG x_left, LONG y_top, LONG x_right, LONG y_bottom);
        int32_t handle_NtGdiIntersectClipRect(const syscall_context& c, hdc dc, LONG x_left, LONG y_top, LONG x_right, LONG y_bottom);
        BOOL handle_NtGdiRectVisible(const syscall_context& c, hdc dc, emulator_object<RECT> rect);
        uint32_t handle_NtGdiGetCharSet(const syscall_context& c, hdc dc);
        uint32_t handle_NtGdiGetSystemPaletteUse(const syscall_context& c, hdc dc);
        int32_t handle_NtGdiExtSelectClipRgn(const syscall_context& c, hdc dc, uint64_t region, LONG mode);
        BOOL handle_NtGdiLineTo(const syscall_context& c, hdc dc, LONG x_end, LONG y_end);
        BOOL handle_NtGdiRectangle(const syscall_context& c, hdc dc, LONG left, LONG top, LONG right, LONG bottom);
        uint32_t handle_NtGdiGetGlyphIndicesW(const syscall_context& c, hdc dc, emulator_pointer text, int32_t char_count,
                                              emulator_pointer glyph_indices, uint32_t flags);
        BOOL handle_NtGdiPolyPolyDraw();
        BOOL handle_NtGdiGradientFill(const syscall_context& c, hdc dc, emulator_pointer vertices, ULONG vertex_count,
                                      emulator_pointer mesh, ULONG mesh_count, ULONG mode);
        BOOL handle_NtGdiPatBlt(const syscall_context& c, hdc dc, LONG x, LONG y, LONG width, LONG height, DWORD rop);
        COLORREF handle_NtGdiSetPixel(const syscall_context& c, hdc dc, int x, int y, COLORREF color);
        COLORREF handle_NtGdiGetPixel(const syscall_context& c, hdc dc, int x, int y);
        BOOL handle_NtGdiBitBlt(const syscall_context& c, hdc dst_dc, int x_dst, int y_dst, int width, int height, hdc src_dc, int x_src,
                                int y_src, DWORD rop, DWORD cr_back_color, FLONG fl);
        BOOL handle_NtGdiStretchBlt(const syscall_context& c, hdc dst_dc, int x_dst, int y_dst, int dst_width, int dst_height, hdc src_dc,
                                    int x_src, int y_src, int src_width, int src_height, DWORD rop, DWORD cr_back_color);
        BOOL handle_NtGdiPolyPatBlt(const syscall_context& c, hdc dc, DWORD rop, emulator_pointer poly, DWORD count, DWORD mode);
        BOOL handle_NtGdiExtTextOutW(const syscall_context& c, hdc dc, LONG x, LONG y, UINT options, emulator_pointer rect,
                                     emulator_pointer text, UINT count, emulator_pointer dx, DWORD code_page);
        BOOL handle_NtGdiGetRealizationInfo(const syscall_context& c, hdc dc, emulator_pointer realization_info);
        BOOL handle_NtGdiFontIsLinked(const syscall_context& c, hdc dc);
        uint32_t handle_NtGdiGetFontData(const syscall_context& c, hdc dc, uint32_t table, uint32_t offset, emulator_pointer buffer,
                                         uint32_t size);
        NTSTATUS handle_NtGdiGetEntry(const syscall_context& c, uint32_t handle_value, emulator_pointer entry_ptr);
        int32_t handle_NtGdiSetIcmMode();
        NTSTATUS handle_NtGdiSetLayout();
        uint64_t handle_NtGdiGetDCObject(const syscall_context& c, hdc dc, int32_t object_type);
        BOOL handle_NtGdiUnrealizeObject(const syscall_context& c, handle h);
        BOOL handle_NtGdiMoveToEx(const syscall_context& c, hdc dc, LONG x, LONG y, emulator_pointer old_point_ptr);
        uint64_t handle_NtGdiSelectBrushLocal(const syscall_context& c, hdc dc, uint32_t brush, emulator_pointer old_brush_ptr);
        uint64_t handle_NtGdiSelectPenLocal(const syscall_context& c, hdc dc, uint32_t pen, emulator_pointer old_pen_ptr);
        hdc handle_NtGdiOpenDCW(const syscall_context& c);
        NTSTATUS handle_NtGdiDdDDIEnumAdapters(const syscall_context& c, emulator_object<EMU_D3DKMT_ENUMADAPTERS> enum_adapters);
        NTSTATUS handle_NtGdiDdDDIEnumAdapters2(const syscall_context& c, emulator_object<EMU_D3DKMT_ENUMADAPTERS2> enum_adapters);
        NTSTATUS handle_NtDxgkEnumAdapters3(const syscall_context& c, emulator_object<EMU_D3DKMT_ENUMADAPTERS3> enum_adapters);
        NTSTATUS handle_NtGdiDdDDIQueryStatistics(const syscall_context& c, emulator_object<EMU_D3DKMT_QUERYSTATISTICS> query);
        NTSTATUS handle_NtDxgkGetProperties(const syscall_context& c, emulator_object<EMU_D3DKMT_GET_PROPERTIES> get_properties);
        NTSTATUS handle_NtDxgkSetProperties(const syscall_context& c, emulator_object<EMU_D3DKMT_GET_PROPERTIES> set_properties);
        NTSTATUS handle_NtGdiDdDDICloseAdapter();

        NTSTATUS handle_NtGdiDdDDISetProcessDeviceRemovalSupport(const syscall_context&, const emulator_object<uint8_t> support)
        {
            return support.try_read() ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
        }

        NTSTATUS handle_NtGdiDdDDIQueryAdapterInfo(const syscall_context& c, emulator_object<EMU_D3DKMT_QUERYADAPTERINFO> query_adapter);
        NTSTATUS handle_NtGdiDdDDICreateDevice(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEDEVICE> device_desc);
        NTSTATUS handle_NtGdiDdDDISetQueuedLimit(const syscall_context& c, emulator_object<EMU_D3DKMT_SETQUEUEDLIMIT> request);
        NTSTATUS handle_NtGdiDdDDISetContextInProcessSchedulingPriority(
            const syscall_context& c, emulator_object<EMU_D3DKMT_SETCONTEXTINPROCESSSCHEDULINGPRIORITY> request);
        NTSTATUS handle_NtGdiDdDDIMakeResident(const syscall_context& c, emulator_object<EMU_D3DDDI_MAKERESIDENT> request);
        NTSTATUS handle_NtGdiDdDDIShareObjects(const syscall_context& c, uint32_t object_count, emulator_pointer object_handles,
                                               emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                               ACCESS_MASK desired_access, emulator_object<handle> shared_handle);
        NTSTATUS handle_NtGdiDdDDICreatePagingQueue(const syscall_context& c,
                                                    emulator_object<EMU_D3DKMT_CREATEPAGINGQUEUE> paging_queue_desc);
        NTSTATUS handle_NtGdiDdDDIDestroyPagingQueue(const syscall_context& c, emulator_object<UINT32> paging_queue_handle);
        NTSTATUS handle_NtGdiDdDDICreateSynchronizationObject(const syscall_context& c,
                                                              emulator_object<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2> sync_object_desc);
        NTSTATUS handle_NtGdiDdDDIDestroySynchronizationObject(const syscall_context& c,
                                                               emulator_object<EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT> sync_object_desc);
        NTSTATUS handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(const syscall_context& c,
                                                              emulator_object<EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2> sync_object_desc);
        NTSTATUS handle_NtGdiDdDDIEscape(const syscall_context& c, emulator_object<EMU_D3DKMT_ESCAPE> escape_desc);
        NTSTATUS handle_NtGdiDdDDICreateContext(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATECONTEXT> context_desc);
        NTSTATUS handle_NtGdiDdDDICreateContextVirtual(const syscall_context& c,
                                                       emulator_object<EMU_D3DKMT_CREATECONTEXTVIRTUAL> context_desc);
        NTSTATUS handle_NtGdiDdDDIRender(const syscall_context& c, emulator_object<EMU_D3DKMT_RENDER> render_desc);
        NTSTATUS handle_NtGdiDdDDISubmitCommand(const syscall_context& c, emulator_object<EMU_D3DKMT_SUBMITCOMMAND> submit_command_desc);
        NTSTATUS handle_NtGdiDdDDIPresent(const syscall_context& c, emulator_object<EMU_D3DKMT_PRESENT> present_desc);
        NTSTATUS handle_NtGdiDdDDICreateAllocation(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEALLOCATION> allocation_desc);
        NTSTATUS handle_NtGdiDdDDIQueryResourceInfo(const syscall_context& c, emulator_object<EMU_D3DKMT_QUERYRESOURCEINFO> resource_info);
        NTSTATUS handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(const syscall_context& c,
                                                                emulator_object<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE> resource_info);
        NTSTATUS handle_NtGdiDdDDIOpenResourceFromNtHandle(const syscall_context& c,
                                                           emulator_object<EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE> open_resource);
        NTSTATUS handle_NtGdiDdDDIOpenResource(const syscall_context& c, emulator_object<EMU_D3DKMT_OPENRESOURCE> open_resource);
        NTSTATUS handle_NtGdiDdDDILock(const syscall_context& c, emulator_object<EMU_D3DKMT_LOCK> lock_desc);
        NTSTATUS handle_NtGdiDdDDIUnlock();
        NTSTATUS handle_NtGdiDdDDIGetDisplayModeList(const syscall_context& c,
                                                     emulator_object<EMU_D3DKMT_GETDISPLAYMODELIST> display_mode_list);
        NTSTATUS handle_NtGdiDdDDIGetSharedPrimaryHandle(const syscall_context& c,
                                                         emulator_object<EMU_D3DKMT_GETSHAREDPRIMARYHANDLE> shared_primary);
        NTSTATUS handle_NtGdiDdDDIConfigureSharedResource(const syscall_context& c,
                                                          emulator_object<EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE> request);
        NTSTATUS handle_NtGdiDdDDIGetDeviceState(const syscall_context& c, emulator_object<EMU_D3DKMT_GETDEVICESTATE> device_state);
        NTSTATUS handle_NtGdiDdDDIMarkDeviceAsError(const syscall_context& c, emulator_object<EMU_D3DKMT_MARKDEVICEASERROR> mark_error);
        NTSTATUS handle_NtGdiDdDDIQueryVideoMemoryInfo(const syscall_context& c,
                                                       emulator_object<EMU_D3DKMT_QUERYVIDEOMEMORYINFO> video_memory_info);
        NTSTATUS handle_NtGdiDdDDIGetCachedHybridQueryValue(const syscall_context& c, emulator_object<uint32_t> value);
        NTSTATUS handle_NtGdiDdDDICacheHybridQueryValue();
        NTSTATUS handle_NtGdiDdDDINetDispQueryMiracastDisplayDeviceSupport(
            const syscall_context& c, emulator_object<EMU_D3DKMT_MIRACAST_DISPLAY_DEVICE_CAPS> display_caps);
        NTSTATUS handle_NtGdiDdDDIDestroyAllocation2(const syscall_context& c,
                                                     emulator_object<EMU_D3DKMT_DESTROYALLOCATION2> destroy_allocation);
        NTSTATUS handle_NtGdiDdDDIDestroyAllocation(const syscall_context& c,
                                                    emulator_object<EMU_D3DKMT_DESTROYALLOCATION> destroy_allocation);
        NTSTATUS handle_NtGdiDdDDIDestroyContext(const syscall_context& c, emulator_object<uint32_t> context_desc);
        NTSTATUS handle_NtGdiDdDDIDestroyDevice(const syscall_context& c, emulator_object<uint32_t> device_desc);
        NTSTATUS handle_NtGdiDdDDICreateDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create_dc);
        NTSTATUS handle_NtGdiDdDDIDestroyDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy_dc);
        NTSTATUS handle_NtGdiDdDDIOpenAdapterFromLuid(const syscall_context& c,
                                                      emulator_object<EMU_D3DKMT_OPENADAPTERFROMLUID> open_adapter);
        NTSTATUS handle_NtGdiDdDDIOpenAdapterFromHdc(const syscall_context& c, emulator_object<EMU_D3DKMT_OPENADAPTERFROMHDC> open_adapter);
        NTSTATUS handle_NtGdiDdDDIWaitForVerticalBlankEvent();
        NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromGpu(
            const syscall_context& c, emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU> wait_desc);
        NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromCpu(
            const syscall_context& c, emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU> wait_desc);
        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromGpu();
        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromGpu2(
            const syscall_context& c, emulator_object<EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2> signal_desc);
        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromCpu(
            const syscall_context& c, emulator_object<EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU> signal_desc);

        // syscalls/composition.cpp:
        NTSTATUS handle_NtDCompositionGetFrameStatistics(const syscall_context& c, emulator_pointer statistics, emulator_pointer details);
        NTSTATUS handle_NtCreateCompositionSurfaceHandle(const syscall_context& c,
                                                         emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                         ACCESS_MASK desired_access, emulator_object<handle> surface_handle);
        NTSTATUS handle_NtBindCompositionSurface(const syscall_context& c, handle surface_handle, uint32_t flags, uint32_t window_mode,
                                                 uint8_t bind_flags, emulator_pointer binding_info, emulator_object<uint64_t> binding_id);
        NTSTATUS handle_NtUnBindCompositionSurface(const syscall_context& c, handle surface_handle, uint32_t flags);
        NTSTATUS handle_NtNotifyPresentToCompositionSurface(const syscall_context& c, handle surface_handle,
                                                            emulator_pointer present_history_token);
        NTSTATUS handle_NtDCompositionCreateChannel(const syscall_context& c, emulator_pointer channel, emulator_object<uint32_t> size,
                                                    emulator_pointer buffer);
        NTSTATUS handle_NtQueryCompositionSurfaceStatistics(const syscall_context& c, handle surface_handle, emulator_pointer statistics);
        NTSTATUS handle_NtDCompositionDestroyChannel(const syscall_context& c, uint32_t channel_id);
        NTSTATUS handle_NtDCompositionSetChannelConnectionId(const syscall_context& c, uint32_t channel_id);
        NTSTATUS handle_NtDCompositionCommitChannel(const syscall_context& c, uint32_t channel_id,
                                                    emulator_object<ULONG> processed_commands, emulator_object<BOOLEAN> commands_pending);
        NTSTATUS handle_NtDCompositionGetBatchId(const syscall_context& c, uint32_t channel_id, ULONG type,
                                                 emulator_object<ULONG> batch_id);
        NTSTATUS handle_NtDCompositionBoostCompositorClock();
        BOOL handle_NtUserCreateDCompositionHwndTarget(const syscall_context& c);

        // syscalls/trace.cpp:
        NTSTATUS handle_NtTraceControl(const syscall_context& c, ULONG function_code, uint64_t input_buffer, ULONG input_buffer_length,
                                       uint64_t output_buffer, ULONG output_buffer_length, emulator_object<ULONG> return_length);

        // syscalls/io_completion.cpp:
        NTSTATUS handle_NtCreateIoCompletion(const syscall_context& c, emulator_object<handle> io_completion_handle,
                                             ACCESS_MASK desired_access,
                                             emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                             ULONG number_of_concurrent_threads);
        NTSTATUS handle_NtSetIoCompletion(const syscall_context& c, handle io_completion_handle, emulator_pointer key_context,
                                          emulator_pointer apc_context, NTSTATUS io_status,
                                          EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) io_status_information);
        NTSTATUS handle_NtSetIoCompletionEx(const syscall_context& c, handle io_completion_handle, handle io_completion_packet_handle,
                                            emulator_pointer key_context, emulator_pointer apc_context, NTSTATUS io_status,
                                            EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) io_status_information);
        NTSTATUS handle_NtRemoveIoCompletion(const syscall_context& c, handle io_completion_handle,
                                             emulator_object<emulator_pointer> key_context, emulator_object<emulator_pointer> apc_context,
                                             emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                             emulator_object<LARGE_INTEGER> timeout);
        NTSTATUS handle_NtRemoveIoCompletionEx(
            const syscall_context& c, handle io_completion_handle,
            emulator_object<FILE_IO_COMPLETION_INFORMATION<EmulatorTraits<Emu64>>> io_completion_information, ULONG count,
            emulator_object<ULONG> num_entries_removed, emulator_object<LARGE_INTEGER> timeout, BOOLEAN alertable);
        NTSTATUS handle_NtCreateWaitCompletionPacket(const syscall_context& c, emulator_object<handle> wait_packet_handle,
                                                     ACCESS_MASK desired_access,
                                                     emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
        NTSTATUS handle_NtAssociateWaitCompletionPacket(const syscall_context& c, handle wait_completion_packet_handle,
                                                        handle io_completion_handle, handle target_object_handle,
                                                        emulator_pointer key_context, emulator_pointer apc_context, NTSTATUS io_status,
                                                        EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) io_status_information,
                                                        emulator_object<BOOLEAN> already_signaled);
        NTSTATUS handle_NtCancelWaitCompletionPacket(const syscall_context& c, handle wait_completion_packet_handle,
                                                     BOOLEAN remove_signaled_packet);

        // syscalls/worker_factory.cpp:
        NTSTATUS handle_NtCreateWorkerFactory(const syscall_context& c, emulator_object<handle> worker_factory_handle,
                                              ACCESS_MASK desired_access,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              handle io_completion_handle, handle worker_process_handle, emulator_pointer start_routine,
                                              emulator_pointer start_parameter, ULONG max_thread_count,
                                              EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T) stack_reserve,
                                              EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T) stack_commit);
        NTSTATUS handle_NtWorkerFactoryWorkerReady(const syscall_context& c, handle worker_factory_handle);
        NTSTATUS handle_NtSetInformationWorkerFactory(const syscall_context& c, handle worker_factory_handle,
                                                      WORKERFACTORYINFOCLASS info_class, emulator_pointer worker_factory_information,
                                                      ULONG worker_factory_information_length);
        NTSTATUS handle_NtQueryInformationWorkerFactory(const syscall_context& c, handle worker_factory_handle,
                                                        WORKERFACTORYINFOCLASS info_class, emulator_pointer worker_factory_information,
                                                        ULONG worker_factory_information_length, emulator_object<ULONG> return_length);
        NTSTATUS handle_NtShutdownWorkerFactory(const syscall_context& c, handle worker_factory_handle,
                                                emulator_object<LONG> pending_worker_count);
        NTSTATUS handle_NtReleaseWorkerFactoryWorker(const syscall_context& c, handle worker_factory_handle);
        NTSTATUS handle_NtWaitForWorkViaWorkerFactory(const syscall_context& c, handle worker_factory_handle,
                                                      emulator_object<FILE_IO_COMPLETION_INFORMATION<EmulatorTraits<Emu64>>> mini_packets,
                                                      ULONG count, emulator_object<ULONG> packets_returned, emulator_pointer deferred_work);

        NTSTATUS handle_NtQueryPerformanceCounter(const syscall_context& c, const emulator_object<LARGE_INTEGER> performance_counter,
                                                  const emulator_object<LARGE_INTEGER> performance_frequency)
        {
            try
            {
#ifdef _WIN32
                // The guest reads the host's KUSER_SHARED_DATA, whose QPC frequency and bias describe the host's counter.
                if (c.win_emu.emu().guest_sees_host_shared_data())
                {
                    LARGE_INTEGER counter{};
                    LARGE_INTEGER frequency{};
                    QueryPerformanceCounter(&counter);
                    QueryPerformanceFrequency(&frequency);
                    if (performance_counter)
                    {
                        performance_counter.write(counter);
                    }
                    if (performance_frequency)
                    {
                        performance_frequency.write(frequency);
                    }
                    return STATUS_SUCCESS;
                }
#endif

                if (performance_counter)
                {
                    // Read before the TSC: the call keeps its clock's first reading, so a page anchored to it never runs ahead
                    // of the steady clock.
                    const auto now = c.win_emu.clock().steady_now();
                    // With the reference TSC page this is the value ntdll computes from it in user mode, from the same TSC.
                    const auto tsc = c.proc.kusd.reference_tsc_page() ? c.emu.read_native_timestamp_counter() : std::nullopt;
                    performance_counter.access([&](LARGE_INTEGER& value) {
                        value.QuadPart =
                            tsc ? static_cast<LONGLONG>(c.proc.kusd.query_performance_counter(*tsc)) : now.time_since_epoch().count();
                    });
                }

                if (performance_frequency)
                {
                    performance_frequency.access([&](LARGE_INTEGER& value) {
                        value.QuadPart = c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.QpcFrequency; }); //
                    });
                }

                return STATUS_SUCCESS;
            }
            catch (...)
            {
                return STATUS_ACCESS_VIOLATION;
            }
        }

        NTSTATUS handle_NtManageHotPatch()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtApphelpCacheControl()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtDeviceIoControlFile(const syscall_context& c, const handle file_handle, const handle event,
                                              const emulator_pointer /*PIO_APC_ROUTINE*/ apc_routine, const emulator_pointer apc_context,
                                              const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                              const ULONG io_control_code, const emulator_pointer input_buffer,
                                              const ULONG input_buffer_length, const emulator_pointer output_buffer,
                                              const ULONG output_buffer_length)
        {
            auto resolved_file_handle = c.proc.resolve_object_pseudo_handle(file_handle, c.vcpu.active_thread);
            if (file_handle == STDIN_HANDLE || file_handle == STDOUT_HANDLE)
            {
                resolved_file_handle = c.proc.console_handle;
            }

            auto* device = c.proc.devices.get(resolved_file_handle);
            if (!device)
            {
                const auto* file_entry = c.proc.files.get(resolved_file_handle);
                if (!file_entry)
                {
                    return STATUS_INVALID_HANDLE;
                }

                return handle_file_io_control(c, *file_entry, event, apc_routine, apc_context, io_status_block, io_control_code,
                                              input_buffer, input_buffer_length, output_buffer, output_buffer_length);
            }

            // IopXxxControlFile references the file handle first and the event second, so an invalid file handle wins over a
            // bad event. check_completion_event resolves the event before comparing its type.
            if (const auto status = check_completion_event(c, event); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (auto* e = c.proc.events.get(event))
            {
                e->set_signaled(false);
            }

            io_device_context context{c.emu};
            context.source_handle = file_handle;
            context.event = c.proc.reference_of(event);
            context.event_low_bit = (event.bits & 1) != 0;
            context.apc_routine = apc_routine;
            context.apc_context = apc_context;
            context.io_status_block = io_status_block;
            context.io_control_code = io_control_code;
            context.input_buffer = input_buffer;
            context.input_buffer_length = input_buffer_length;
            context.output_buffer = output_buffer;
            context.output_buffer_length = output_buffer_length;
            context.vcpu = &c.vcpu;

            attach_wow64_io_status_block(c, context);

            try
            {
                return device->execute_ioctl(c.win_emu, context);
            }
            catch (const std::exception& e)
            {
                c.win_emu.log.error("NtDeviceIoControlFile: device '%s' ioctl 0x%X threw: %s (in=%u out=%u)\n",
                                    u16_to_u8(device->get_device_name()).c_str(), static_cast<unsigned>(io_control_code), e.what(),
                                    static_cast<unsigned>(input_buffer_length), static_cast<unsigned>(output_buffer_length));
                throw;
            }
            catch (...)
            {
                c.win_emu.log.error("NtDeviceIoControlFile: device '%s' ioctl 0x%X threw unknown exception (in=%u out=%u)\n",
                                    u16_to_u8(device->get_device_name()).c_str(), static_cast<unsigned>(io_control_code),
                                    static_cast<unsigned>(input_buffer_length), static_cast<unsigned>(output_buffer_length));
                throw;
            }
        }

        NTSTATUS handle_NtQueryWnfStateData(const syscall_context& c, const emulator_object<uint64_t> state_name,
                                            const emulator_pointer /*type_id*/, const emulator_pointer /*explicit_scope*/,
                                            const emulator_object<ULONG> change_stamp, const emulator_pointer buffer,
                                            const emulator_object<ULONG> buffer_size)
        {
            const auto name = state_name.try_read();
            if (!name)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            constexpr uint64_t max_data_scope = 5;
            const auto decoded = *name ^ wnf_state_name_key;
            if ((decoded & 0xF) != 1 || ((decoded >> 6) & 0xF) > max_data_scope)
            {
                return STATUS_INVALID_PARAMETER;
            }

            // As 19041, the change stamp, the buffer size and the buffer (for that size) are probed for writing before the name
            // is looked up, so an output that cannot be written fails the call before anything is written.
            const auto size = buffer_size.try_read();
            if (!size)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (const auto status = probe_range(c.win_emu, change_stamp.value(), sizeof(ULONG), memory_permission::write);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            if (const auto status = probe_range(c.win_emu, buffer_size.value(), sizeof(ULONG), memory_permission::write);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            if (const auto status = *size != 0 ? probe_range(c.win_emu, buffer, *size, memory_permission::write) : STATUS_SUCCESS;
                status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto state = c.proc.wnf_states.find(*name);
            if (state == c.proc.wnf_states.end())
            {
                change_stamp.write(0);
                buffer_size.write(0);
                return STATUS_SUCCESS;
            }

            const auto data_size = static_cast<ULONG>(state->second.data.size());
            change_stamp.write(state->second.change_stamp);
            buffer_size.write(data_size);
            if (*size < data_size)
            {
                return STATUS_BUFFER_TOO_SMALL;
            }

            if (data_size != 0)
            {
                c.emu.write_memory(buffer, state->second.data.data(), data_size);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueryWnfStateNameInformation()
        {
            // puts("NtQueryWnfStateNameInformation not supported");
            // return STATUS_NOT_SUPPORTED;
            return STATUS_SUCCESS;
        }

        // KeTestAlertThread: a pending user-mode alert is taken (STATUS_ALERTED); without one, queued user APCs are delivered.
        NTSTATUS handle_NtTestAlert(const syscall_context& c)
        {
            if (auto& thread = c.thread(); thread.user_alerted)
            {
                thread.user_alerted = false;
                return STATUS_ALERTED;
            }

            c.win_emu.yield_thread(c.vcpu, true);
            return STATUS_SUCCESS;
        }

        BOOL handle_NtUserSystemParametersInfo(const syscall_context& c, uint32_t action, uint32_t param, emulator_pointer value,
                                               uint32_t win_ini);
        BOOL handle_NtUserSystemParametersInfoForDpi(const syscall_context& c, uint32_t action, uint32_t param, emulator_pointer value,
                                                     uint32_t win_ini, uint32_t dpi);

        BOOL handle_NtUserIsWindowBroadcastingDpiToChildren()
        {
            return FALSE;
        }

        NTSTATUS handle_NtUpdateWnfStateData()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtCreateWnfStateName()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDeleteWnfStateName()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateJobObject(const syscall_context& c, const emulator_object<handle> job_handle,
                                          const ACCESS_MASK /*desired_access*/,
                                          const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!job_handle)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            job_object job{};
            if (object_attributes)
            {
                const auto attributes = object_attributes.read();
                if (attributes.ObjectName)
                {
                    job.name = read_unicode_string(c.emu, attributes.ObjectName);
                }
            }

            if (!job.name.empty())
            {
                for (auto& entry : c.proc.jobs)
                {
                    if (entry.second.name == job.name)
                    {
                        job_handle.write(c.proc.jobs.open_by_index(entry.first, get_handle_attributes(object_attributes)));
                        return STATUS_OBJECT_NAME_EXISTS;
                    }
                }
            }

            const auto handle = c.proc.jobs.store(std::move(job));
            (void)c.proc.jobs.set_attributes(handle, get_handle_attributes(object_attributes));
            job_handle.write(handle);
            return STATUS_SUCCESS;
        }

        constexpr uint32_t job_basic_limit_information_class = 2;
        constexpr uint32_t job_basic_ui_restrictions_class = 4;
        constexpr uint32_t job_associate_completion_port_information_class = 7;
        constexpr uint32_t job_extended_limit_information_class = 9;
        constexpr uint32_t job_object_msg_new_process = 6;

#ifdef _WIN32
        static_assert(job_basic_limit_information_class == JobObjectBasicLimitInformation);
        static_assert(job_basic_ui_restrictions_class == JobObjectBasicUIRestrictions);
        static_assert(job_extended_limit_information_class == JobObjectExtendedLimitInformation);
        static_assert(job_associate_completion_port_information_class == JobObjectAssociateCompletionPortInformation);
        static_assert(job_object_msg_new_process == JOB_OBJECT_MSG_NEW_PROCESS);
        static_assert(job_object::limit_flags_offset == offsetof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION, BasicLimitInformation.LimitFlags));
#ifdef _WIN64
        static_assert(job_object::extended_limit_information_size == sizeof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION));
        static_assert(job_object::basic_limit_information_size == sizeof(JOBOBJECT_BASIC_LIMIT_INFORMATION));
#endif
#endif

        NTSTATUS handle_NtQueryInformationJobObject(const syscall_context& c, const handle job_handle, const uint32_t info_class,
                                                    const uint64_t info, const ULONG length, const emulator_object<ULONG> return_length)
        {
            const auto* job = c.proc.jobs.get(job_handle);
            if (!job)
            {
                return STATUS_INVALID_HANDLE;
            }

            std::span<const uint8_t> data{};
            if (info_class == job_basic_ui_restrictions_class)
            {
                data = {reinterpret_cast<const uint8_t*>(&job->ui_restrictions), sizeof(job->ui_restrictions)};
            }
            else if (info_class == job_basic_limit_information_class)
            {
                data = std::span{job->extended_limits}.first(job_object::basic_limit_information_size);
            }
            else if (info_class == job_extended_limit_information_class)
            {
                data = job->extended_limits;
            }
            else
            {
                c.win_emu.log.error("Unsupported job object info class: %X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            if (length < data.size())
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            c.emu.write_memory(info, data.data(), data.size());
            return_length.write_if_valid(static_cast<ULONG>(data.size()));
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSetInformationJobObject(const syscall_context& c, const handle job_handle, const uint32_t info_class,
                                                  const uint64_t info, const ULONG length)
        {
            auto* job = c.proc.jobs.get(job_handle);
            if (!job)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (info_class == job_basic_ui_restrictions_class)
            {
                if (length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                job->ui_restrictions = c.emu.read_memory<ULONG>(info);
                return STATUS_SUCCESS;
            }

            if (info_class == job_associate_completion_port_information_class)
            {
                if (length != 2 * sizeof(EmulatorTraits<Emu64>::PVOID))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                if (job->completion_port)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto port = c.proc.io_completions.retain(c.emu.read_memory<handle>(info + sizeof(EmulatorTraits<Emu64>::PVOID)));
                if (!port)
                {
                    return STATUS_INVALID_HANDLE;
                }

                job->completion_key = c.emu.read_memory<uint64_t>(info);
                job->completion_port = *port;
                for (const auto& member : job->processes)
                {
                    c.proc.post_job_notification(*job, job_object_msg_new_process, member.process_id);
                }
                return STATUS_SUCCESS;
            }

            if (info_class != job_extended_limit_information_class)
            {
                c.win_emu.log.error("Unsupported job object info class: %X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            if (length != job_object::extended_limit_information_size)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            if (!info)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            constexpr uint32_t kill_on_job_close = 0x2000;
            constexpr uint32_t breakaway_ok = 0x0800;
            constexpr uint32_t silent_breakaway_ok = 0x1000;
            constexpr uint32_t die_on_unhandled_exception = 0x0400;
            constexpr uint32_t supported_limit_flags = kill_on_job_close | breakaway_ok | silent_breakaway_ok | die_on_unhandled_exception;

#ifdef _WIN32
            static_assert(job_object::limit_flags_offset ==
                          offsetof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION, BasicLimitInformation.LimitFlags));
            static_assert(kill_on_job_close == JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
            static_assert(breakaway_ok == JOB_OBJECT_LIMIT_BREAKAWAY_OK);
            static_assert(silent_breakaway_ok == JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK);
            static_assert(die_on_unhandled_exception == JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION);
#ifdef _WIN64
            static_assert(job_object::extended_limit_information_size == sizeof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION));
#endif
#endif

            const auto limit_flags = c.emu.read_memory<uint32_t>(info + job_object::limit_flags_offset);
            if (limit_flags & ~supported_limit_flags)
            {
                return STATUS_NOT_SUPPORTED;
            }

            // Only kill-on-close is enforced; the other limits, such as the active process count, are kept but not applied.
            c.emu.read_memory(info, job->extended_limits.data(), job->extended_limits.size());
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAssignProcessToJobObject(const syscall_context& c, const handle job_handle, const handle process_handle)
        {
            auto* job = c.proc.jobs.get(job_handle);
            if (!job)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (c.proc.is_current_process_handle(process_handle))
            {
                job->contains_current_process = true;
                return STATUS_SUCCESS;
            }

            const auto* process = c.proc.processes.get(process_handle);
            if (!process || !process->process)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (std::ranges::none_of(job->processes,
                                     [&](const job_object::member& member) { return member.process == process->process.value; }))
            {
                job->processes.push_back({.process = process->process.value, .process_id = process->id});
                job->active_process_zero_reported = false;
                c.proc.post_job_notification(*job, job_object_msg_new_process, process->id);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtTerminateJobObject(const syscall_context& c, const handle job_handle, const NTSTATUS exit_status)
        {
            const auto* job = c.proc.jobs.get(job_handle);
            if (!job)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (auto* manager = c.win_emu.processes())
            {
                for (const auto& member : job->processes)
                {
                    (void)manager->terminate_process(managed_process{.value = member.process}, static_cast<uint32_t>(exit_status));
                }
            }

            if (job->contains_current_process)
            {
                return handle_NtTerminateProcess(c, CURRENT_PROCESS, exit_status);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAddAtomEx(const syscall_context& c, const uint64_t atom_name, const ULONG length,
                                    const emulator_object<RTL_ATOM> atom, const ULONG /*flags*/)
        {
            constexpr ULONG max_atom_name_length = 255;
            if (length > max_atom_name_length * sizeof(char16_t))
            {
                return STATUS_INVALID_PARAMETER;
            }

            std::u16string name{};
            name.resize((length + 1) / sizeof(char16_t));

            if (!c.emu.try_read_memory(atom_name, name.data(), length))
            {
                return STATUS_ACCESS_VIOLATION;
            }
            name.resize(length / sizeof(char16_t));

            uint16_t index = c.proc.add_or_find_atom(name);
            atom.write(index);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAddAtom(const syscall_context& c, const uint64_t atom_name, const ULONG length,
                                  const emulator_object<RTL_ATOM> atom)
        {
            return handle_NtAddAtomEx(c, atom_name, length, atom, 0);
        }

        NTSTATUS handle_NtDeleteAtom(const syscall_context& c, const RTL_ATOM atom)
        {
            c.proc.delete_atom(atom);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtFindAtom(const syscall_context& c, const uint64_t atom_name, const ULONG length,
                                   const emulator_object<uint16_t> atom)
        {
            const auto name = read_string<char16_t>(c.emu, atom_name, length / 2);
            const auto index = c.proc.find_atom(name);
            if (!index)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            if (atom)
            {
                atom.write(*index);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueryDebugFilterState()
        {
            return FALSE;
        }

        NTSTATUS handle_NtUserGetDpiForCurrentProcess()
        {
            return 96;
        }

        NTSTATUS handle_NtUserModifyUserStartupInfoFlags()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSystemDebugControl()
        {
            return STATUS_DEBUGGER_INACTIVE;
        }

        NTSTATUS handle_NtRequestWaitReplyPort()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtUserGetProcessUIContextInformation()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtSubscribeWnfStateChange()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtUnsubscribeWnfStateChange()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSetWnfProcessNotificationEvent()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtNotifyChangeDirectoryFileEx()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtAllocateLocallyUniqueId(const syscall_context& c, const emulator_object<LUID> luid)
        {
            luid.access([&](LUID& l) {
                const std::uint64_t value = c.proc.next_luid++;
                l.LowPart = static_cast<std::uint32_t>(value);
                l.HighPart = static_cast<std::int32_t>(value >> 32);
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAllocateUuids(const syscall_context& c, const emulator_object<ULARGE_INTEGER> time,
                                        const emulator_object<ULONG> range, const emulator_object<ULONG> sequence,
                                        const emulator_pointer seed)
        {
            const auto system_time = utils::convert_to_ksystem_time(c.win_emu.clock().system_now());
            const uint64_t current_time = (static_cast<uint64_t>(static_cast<DWORD>(system_time.High1Time)) << 32) | system_time.LowPart;

            if (c.proc.next_uuid_time == 0)
            {
                auto seed_value = current_time ^ c.win_emu.clock().timestamp_counter() ^ c.proc.ntdll_image_base;
                for (auto& byte : c.proc.uuid_seed)
                {
                    seed_value ^= seed_value << 13;
                    seed_value ^= seed_value >> 7;
                    seed_value ^= seed_value << 17;
                    byte = static_cast<uint8_t>(seed_value);
                }

                c.proc.uuid_seed[0] = static_cast<uint8_t>((c.proc.uuid_seed[0] | 0x02) & ~0x01);
                c.proc.uuid_sequence = static_cast<uint32_t>(seed_value) & 0x3FFF;
            }

            constexpr ULONG uuid_range = 10000;
            const uint64_t uuid_time = std::max(current_time, c.proc.next_uuid_time);
            c.proc.next_uuid_time = uuid_time + uuid_range;

            time.write(ULARGE_INTEGER{.QuadPart = uuid_time});
            range.write(uuid_range);
            sequence.write(c.proc.uuid_sequence);
            c.emu.write_memory(seed, c.proc.uuid_seed.data(), c.proc.uuid_seed.size());

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAllocateReserveObject(const syscall_context& c, const emulator_object<handle> memory_reserve_handle,
                                                const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                const DWORD type)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            std::u16string name{};
            if (object_attributes)
            {
                const auto attributes = object_attributes.read();
                if (attributes.ObjectName != 0)
                {
                    name = read_unicode_string(c.emu, attributes.ObjectName);
                }
            }

            switch (type)
            {
            case 1: { // MemoryReserveIoCompletion
                // TODO: This probably isn't 100% correct.
                wait_completion_packet packet{};
                packet.name = std::move(name);
                const auto handle = c.proc.wait_completion_packets.store(std::move(packet));
                (void)c.proc.wait_completion_packets.set_attributes(handle, get_handle_attributes(object_attributes));
                memory_reserve_handle.write(handle);
                return STATUS_SUCCESS;
            }
            case 0:
            default: { // MemoryReserveUserApc
                return STATUS_NOT_SUPPORTED;
            }
            }
        }

        // Directory changes are not tracked, so a watch stays pending, and so does the directory handle callers without an
        // event wait on. Completing it at once reports a change that never happened, and watchers that rescan and watch
        // again then spin forever.
        NTSTATUS handle_NtNotifyChangeDirectoryFile(const syscall_context& c, const handle file_handle, const handle event_handle,
                                                    const uint64_t /*apc_routine*/, const uint64_t /*apc_context*/,
                                                    const uint64_t io_status_block)
        {
            auto* directory = c.proc.files.get(file_handle);
            if (!directory)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!directory->is_directory())
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto* event = c.proc.events.get(event_handle);
            if (event_handle != 0 && !event)
            {
                return STATUS_INVALID_HANDLE;
            }

            directory_change_watch watch{
                .thread_id = c.thread().id,
                .io_status_block = io_status_block,
            };
            if (event)
            {
                watch.event = c.proc.retain_object(event_handle).value_or(object_reference{});
                event->set_signaled(false);
            }
            directory->change_watches.push_back(watch);

            return STATUS_PENDING;
        }

    }

    // NOLINTNEXTLINE(readability-function-size,hicpp-function-size)
    void syscall_dispatcher::add_handlers(std::map<std::string, syscall_handler>& handler_mapping)
    {
#define add_handler(syscall)                                                            \
    do                                                                                  \
    {                                                                                   \
        handler_mapping[#syscall] = make_syscall_handler<syscalls::handle_##syscall>(); \
    } while (0)

        add_handler(NtSetInformationThread);
        add_handler(NtSetThreadExecutionState);
        add_handler(NtSetEvent);
        add_handler(NtPulseEvent);
        add_handler(NtClose);
        add_handler(NtOpenKey);
        add_handler(NtAllocateVirtualMemory);
        add_handler(NtQueryInformationProcess);
        add_handler(NtSetInformationProcess);
        add_handler(NtSetInformationVirtualMemory);
        add_handler(NtGetWriteWatch);
        add_handler(NtResetWriteWatch);
        add_handler(NtFreeVirtualMemory);
        add_handler(NtQueryVirtualMemory);
        add_handler(NtOpenThread);
        add_handler(NtOpenThreadToken);
        add_handler(NtImpersonateAnonymousToken);
        add_handler(NtOpenThreadTokenEx);
        add_handler(NtQueryPerformanceCounter);
        add_handler(NtQuerySystemInformation);
        add_handler(NtPowerInformation);
        add_handler(NtCreateEvent);
        add_handler(NtProtectVirtualMemory);
        add_handler(NtLockVirtualMemory);
        add_handler(NtUnlockVirtualMemory);
        add_handler(NtFlushVirtualMemory);
        add_handler(NtOpenDirectoryObject);
        add_handler(NtCreateDirectoryObject);
        add_handler(NtTraceEvent);
        add_handler(NtAllocateVirtualMemoryEx);
        add_handler(NtCreateIoCompletion);
        add_handler(NtSetIoCompletion);
        add_handler(NtSetIoCompletionEx);
        add_handler(NtRemoveIoCompletion);
        add_handler(NtCreateWaitCompletionPacket);
        add_handler(NtCreateWorkerFactory);
        add_handler(NtWorkerFactoryWorkerReady);
        add_handler(NtSetInformationWorkerFactory);
        add_handler(NtQueryInformationWorkerFactory);
        add_handler(NtShutdownWorkerFactory);
        add_handler(NtWaitForWorkViaWorkerFactory);
        add_handler(NtManageHotPatch);
        add_handler(NtOpenSection);
        add_handler(NtMapViewOfSection);
        add_handler(NtMapViewOfSectionEx);
        add_handler(NtOpenSymbolicLinkObject);
        add_handler(NtQuerySymbolicLinkObject);
        add_handler(NtQuerySystemInformationEx);
        add_handler(NtOpenFile);
        add_handler(NtQueryVolumeInformationFile);
        add_handler(NtApphelpCacheControl);
        add_handler(NtCreateSection);
        add_handler(NtCreateSectionEx);
        add_handler(NtQuerySection);
        add_handler(NtConnectPort);
        add_handler(NtSecureConnectPort);
        add_handler(NtCreateFile);
        add_handler(NtDeviceIoControlFile);
        add_handler(NtQueryWnfStateData);
        add_handler(NtSubscribeWnfStateChange);
        add_handler(NtOpenProcess);
        add_handler(NtOpenProcessToken);
        add_handler(NtOpenProcessTokenEx);
        add_handler(NtQuerySecurityAttributesToken);
        add_handler(NtAdjustPrivilegesToken);
        add_handler(NtSetInformationToken);
        add_handler(NtQuerySecurityPolicy);
        add_handler(NtQueryLicenseValue);
        add_handler(NtTestAlert);
        add_handler(NtContinue);
        add_handler(NtContinueEx);
        add_handler(NtTerminateProcess);
        add_handler(NtFlushProcessWriteBuffers);
        add_handler(NtWriteFile);
        add_handler(NtCancelIoFileEx);
        add_handler(NtCancelIoFile);
        add_handler(NtCopyFileChunk);
        add_handler(NtLockFile);
        add_handler(NtUnlockFile);
        add_handler(NtRaiseHardError);
        add_handler(NtCreateSemaphore);
        add_handler(NtOpenSemaphore);
        add_handler(NtReadVirtualMemory);
        add_handler(NtWriteVirtualMemory);
        add_handler(NtQueryInformationToken);
        add_handler(NtDxgkIsFeatureEnabled);
        add_handler(NtAddAtomEx);
        add_handler(NtAddAtom);
        add_handler(NtFindAtom);
        add_handler(NtDeleteAtom);
        add_handler(NtUserGetAtomName);
        add_handler(NtInitializeNlsFiles);
        add_handler(NtUnmapViewOfSection);
        add_handler(NtUnmapViewOfSectionEx);
        add_handler(NtDuplicateObject);
        add_handler(NtQueryInformationThread);
        add_handler(NtQueryWnfStateNameInformation);
        add_handler(NtAlpcSendWaitReceivePort);
        add_handler(NtGdiInit);
        add_handler(NtGdiGetDeviceCaps);
        add_handler(NtGdiGetDeviceCapsAll);
        add_handler(NtGdiGetNearestColor);
        add_handler(NtGdiSetBoundsRect);
        add_handler(NtGdiGetBoundsRect);
        add_handler(NtGdiComputeXformCoefficients);
        add_handler(NtGdiFlush);
        add_handler(NtGdiBeginGdiRendering);
        add_handler(NtGdiEndGdiRendering);
        add_handler(NtGdiCreateSolidBrush);
        add_handler(NtGdiCreatePatternBrushInternal);
        add_handler(NtGdiCreatePen);
        add_handler(NtGdiCreateCompatibleDC);
        add_handler(NtGdiSaveDC);
        add_handler(NtGdiRestoreDC);
        add_handler(NtGdiAddFontMemResourceEx);
        add_handler(NtGdiRemoveFontMemResourceEx);
        add_handler(NtGdiCreateCompatibleBitmap);
        add_handler(NtGdiCreateBitmap);
        add_handler(NtGdiGetBitmapBits);
        add_handler(NtGdiSetBitmapBits);
        add_handler(NtGdiGetBitmapDimension);
        add_handler(NtGdiSetBitmapDimension);
        add_handler(NtGdiCreateDIBitmapInternal);
        add_handler(NtGdiSetDIBitsToDeviceInternal);
        add_handler(NtGdiGetDIBitsInternal);
        add_handler(NtGdiStretchDIBitsInternal);
        add_handler(NtGdiDeleteObjectApp);
        add_handler(NtGdiSelectBitmap);
        add_handler(NtGdiGetDCforBitmap);
        add_handler(NtGdiGetDCDword);
        add_handler(NtGdiGetDCPoint);
        add_handler(NtGdiGetAndSetDCDword);
        add_handler(NtGdiGetTransform);
        add_handler(NtGdiTransformPoints);
        add_handler(NtGdiScaleWindowExtEx);
        add_handler(NtGdiScaleViewportExtEx);
        add_handler(NtGdiSetBrushOrg);
        add_handler(NtGdiHfontCreate);
        add_handler(NtGdiExtGetObjectW);
        add_handler(NtGdiEnumFonts);
        add_handler(NtGdiGetTextCharsetInfo);
        add_handler(NtGdiQueryFontAssocInfo);
        add_handler(NtGdiGetPublicFontTableChangeCookie);
        add_handler(NtGdiAddFontResourceW);
        add_handler(NtGdiGetTextMetricsW);
        add_handler(NtGdiGetTextFaceW);
        add_handler(NtGdiGetKerningPairs);
        add_handler(NtGdiGetTextExtent);
        add_handler(NtGdiGetTextExtentExW);
        add_handler(NtGdiGetCharWidthW);
        add_handler(NtGdiGetCharABCWidthsW);
        add_handler(NtGdiGetGlyphOutline);
        add_handler(NtGdiGetGlyphIndicesW);
        add_handler(NtGdiCreateRectRgn);
        add_handler(NtGdiEqualRgn);
        add_handler(NtGdiCombineRgn);
        add_handler(NtGdiGetRandomRgn);
        add_handler(NtGdiGetRgnBox);
        add_handler(NtGdiGetRegionData);
        add_handler(NtGdiGetAppClipBox);
        add_handler(NtGdiExcludeClipRect);
        add_handler(NtGdiIntersectClipRect);
        add_handler(NtGdiRectVisible);
        add_handler(NtGdiGetCharSet);
        add_handler(NtGdiGetSystemPaletteUse);
        add_handler(NtGdiExtSelectClipRgn);
        add_handler(NtGdiLineTo);
        add_handler(NtGdiRectangle);
        add_handler(NtGdiPolyPolyDraw);
        add_handler(NtGdiGradientFill);
        add_handler(NtGdiPatBlt);
        add_handler(NtGdiBitBlt);
        add_handler(NtGdiStretchBlt);
        add_handler(NtGdiTransparentBlt);
        add_handler(NtGdiAlphaBlend);
        add_handler(NtGdiPolyPatBlt);
        add_handler(NtGdiExtTextOutW);
        add_handler(NtGdiGetRealizationInfo);
        add_handler(NtGdiFontIsLinked);
        add_handler(NtGdiGetFontData);
        add_handler(NtGdiGetEntry);
        add_handler(NtGdiInit2);
        add_handler(NtGdiMoveToEx);
        add_handler(NtGdiSelectBrushLocal);
        add_handler(NtGdiSelectPenLocal);
        add_handler(NtGdiUnrealizeObject);
        add_handler(NtUserGetThreadState);
        add_handler(NtUserSetThreadState);
        add_handler(NtUserProcessConnect);
        add_handler(NtUserInitializeClientPfnArrays);
        add_handler(NtUserRemoteConnectState);
        add_handler(NtUserGetThreadDesktop);
        add_handler(NtOpenKeyEx);
        add_handler(NtUserTraceLoggingSendMixedModeTelemetry);
        add_handler(NtUserDisplayConfigGetDeviceInfo);
        add_handler(NtOpenEvent);
        add_handler(NtGetMUIRegistryInfo);
        add_handler(NtIsUILanguageComitted);
        add_handler(NtQueryDefaultUILanguage);
        add_handler(NtQueryInstallUILanguage);
        add_handler(NtUpdateWnfStateData);
        add_handler(NtCreateWnfStateName);
        add_handler(NtDeleteWnfStateName);
        add_handler(NtRaiseException);
        add_handler(NtQueryInformationJobObject);
        add_handler(NtCreateJobObject);
        add_handler(NtSetInformationJobObject);
        add_handler(NtAssignProcessToJobObject);
        add_handler(NtTerminateJobObject);
        add_handler(NtSetSystemInformation);
        add_handler(NtQueryInformationFile);
        add_handler(NtCreateThreadEx);
        add_handler(NtQueryDebugFilterState);
        add_handler(NtWaitForSingleObject);
        add_handler(NtSignalAndWaitForSingleObject);
        add_handler(NtTerminateThread);
        add_handler(NtDelayExecution);
        add_handler(NtWaitForAlertByThreadId);
        add_handler(NtAlertThreadByThreadIdEx);
        add_handler(NtAlertThreadByThreadId);
        add_handler(NtAlertThread);
        add_handler(NtAlertResumeThread);
        add_handler(NtReadFile);
        add_handler(NtSetInformationFile);
        add_handler(NtUserRegisterWindowMessage);
        add_handler(NtQueryValueKey);
        add_handler(NtQueryMultipleValueKey);
        add_handler(NtQueryKey);
        add_handler(NtGetNlsSectionPtr);
        add_handler(NtAccessCheck);
        add_handler(NtAccessCheckByType);
        add_handler(NtPrivilegeCheck);
        add_handler(NtCreateKey);
        add_handler(NtSetValueKey);
        add_handler(NtDeleteValueKey);
        add_handler(NtDeleteKey);
        add_handler(NtFlushKey);
        add_handler(NtNotifyChangeKey);
        add_handler(NtNotifyChangeMultipleKeys);
        add_handler(NtCreateRegistryTransaction);
        add_handler(NtOpenRegistryTransaction);
        add_handler(NtGetCurrentProcessorNumberEx);
        add_handler(NtGetCurrentProcessorNumber);
        add_handler(NtQueryObject);
        add_handler(NtCompareObjects);
        add_handler(NtQueryAttributesFile);
        add_handler(NtWaitForMultipleObjects);
        add_handler(NtWaitForMultipleObjects32);
        add_handler(NtCreateMutant);
        add_handler(NtReleaseMutant);
        add_handler(NtQueryMutant);
        add_handler(NtCreatePrivateNamespace);
        add_handler(NtOpenPrivateNamespace);
        add_handler(NtDeletePrivateNamespace);
        add_handler(NtDuplicateToken);
        add_handler(NtFilterToken);
        add_handler(NtQueryTimerResolution);
        add_handler(NtSetInformationKey);
        add_handler(NtUserGetKeyboardLayout);
        add_handler(NtUserGetKeyboardLayoutList);
        add_handler(NtUserGetKeyboardLayoutName);
        add_handler(NtQueryDirectoryFileEx);
        add_handler(NtQueryDirectoryFile);
        add_handler(NtUserSystemParametersInfo);
        add_handler(NtUserSystemParametersInfoForDpi);
        add_handler(NtUserIsWindowBroadcastingDpiToChildren);
        add_handler(NtGetContextThread);
        add_handler(NtYieldExecution);
        add_handler(NtUserModifyUserStartupInfoFlags);
        add_handler(NtUserCitSetInfo);
        add_handler(NtUserGetDCEx);
        add_handler(NtUserGetDC);
        add_handler(NtUserGetWindowDC);
        add_handler(NtUserWindowFromDC);
        add_handler(NtUserGetControlBrush);
        add_handler(NtUserGetControlColor);
        add_handler(NtUserFillWindow);
        add_handler(NtUserGetOemBitmapSize);
        add_handler(NtUserSetCapture);
        add_handler(NtUserReleaseCapture);
        add_handler(NtUserRegisterRawInputDevices);
        add_handler(NtUserGetRegisteredRawInputDevices);
        add_handler(NtUserGetRawInputData);
        add_handler(NtUserDefSetText);
        add_handler(NtUserSetWindowState);
        add_handler(NtUserClearWindowState);
        add_handler(NtUserDisableProcessWindowsGhosting);
        add_handler(NtUserBitBltSysBmp);
        add_handler(NtUserGetClientRect);
        add_handler(NtUserBeginPaint);
        add_handler(NtUserEndPaint);
        add_handler(NtUserGetDpiForCurrentProcess);
        add_handler(NtReleaseSemaphore);
        add_handler(NtQuerySemaphore);
        add_handler(NtEnumerateKey);
        add_handler(NtEnumerateValueKey);
        add_handler(NtAlpcCreatePort);
        add_handler(NtAlpcConnectPortEx);
        add_handler(NtAlpcConnectPort);
        add_handler(NtAlpcDisconnectPort);
        add_handler(NtAlpcQueryInformation);
        add_handler(NtAlpcQueryInformationMessage);
        add_handler(NtGetNextThread);
        add_handler(NtSetInformationObject);
        add_handler(NtUserGetCursorPos);
        add_handler(NtUserGetClipCursor);
        add_handler(NtUserTransformPoint);
        add_handler(NtUserShowCursor);
        add_handler(NtUserHideCursorNoCapture);
        add_handler(NtUserClipCursor);
        add_handler(NtUserGetWindowCompositionAttribute);
        add_handler(NtUserSetCursorPos);
        add_handler(NtUserGetKeyState);
        add_handler(NtUserGetAsyncKeyState);
        add_handler(NtUserReleaseDC);
        add_handler(NtUserFindExistingCursorIcon);
        add_handler(NtUserCreateEmptyCursorObject);
        add_handler(NtUserSetCursorIconData);
        add_handler(NtUserSetCursorIconDataEx);
        add_handler(NtUserGetRequiredCursorSizes);
        add_handler(NtUserDestroyCursor);
        add_handler(NtUserGetCursorFrameInfo);
        add_handler(NtUserGetIconInfo);
        add_handler(NtUserGetIconSize);
        add_handler(NtUserDrawIconEx);
        add_handler(NtUserMessageBeep);
        add_handler(NtSetContextThread);
        add_handler(NtUserFindWindowEx);
        add_handler(NtUserMoveWindow);
        add_handler(NtSystemDebugControl);
        add_handler(NtRequestWaitReplyPort);
        add_handler(NtQueryDefaultLocale);
        add_handler(NtSetTimerResolution);
        add_handler(NtSuspendThread);
        add_handler(NtSuspendProcess);
        add_handler(NtResumeProcess);
        add_handler(NtCreateThreadStateChange);
        add_handler(NtChangeThreadState);
        add_handler(NtResumeThread);
        add_handler(NtClearEvent);
        add_handler(NtResetEvent);
        add_handler(NtTraceControl);
        add_handler(NtUserGetProcessUIContextInformation);
        add_handler(NtQueueApcThreadEx2);
        add_handler(NtQueueApcThreadEx);
        add_handler(NtQueueApcThread);
        add_handler(NtCreateUserProcess);
        add_handler(NtCreateNamedPipeFile);
        add_handler(NtFsControlFile);
        add_handler(NtQueryFullAttributesFile);
        add_handler(NtFlushBuffersFile);
        add_handler(NtGetCachedSigningLevel);
        add_handler(NtSetCachedSigningLevel);
        add_handler(NtCompareSigningLevels);
        add_handler(NtAreMappedFilesTheSame);
        add_handler(NtUserGetProcessWindowStation);
        add_handler(NtUserCreateWindowStation);
        add_handler(NtUserSetProcessWindowStation);
        add_handler(NtUserCloseWindowStation);
        add_handler(NtUserCreateDesktopEx);
        add_handler(NtUserOpenInputDesktop);
        add_handler(NtUserCloseDesktop);
        add_handler(NtUserCallHwnd);
        add_handler(NtUserCallHwndLock);
        add_handler(NtUserCallHwndParam);
        add_handler(NtUserCallHwndParamLock);
        add_handler(NtUserCallHwndParamLockSafe);
        add_handler(NtUserCallHwndSafe);
        add_handler(NtUserCallNoParam);
        add_handler(NtUserCallOneParam);
        add_handler(NtUserCallTwoParam);
        add_handler(NtUserRegisterClassExWOW);
        add_handler(NtUserUnregisterClass);
        add_handler(NtUserSetWindowsHookEx);
        add_handler(NtUserSetWindowsHookAW);
        add_handler(NtUserUnhookWindowsHookEx);
        add_handler(NtUserUnhookWindowsHook);
        add_handler(NtUserCallNextHookEx);
        add_handler(NtUserCallMsgFilter);

        add_handler(NtUserCreateWindowEx);
        add_handler(NtUserShowWindow);
        add_handler(NtUserMessageCall);
        add_handler(NtUserGetComboBoxInfo);
        add_handler(NtUserDispatchMessage);
        add_handler(NtUserTranslateMessage);
        add_handler(NtUserGetMessagePos);
        add_handler(NtUserGetMessage);
        add_handler(NtUserUpdateClientRect);
        add_handler(NtUserScrollWindowEx);
        add_handler(NtUserPeekMessage);
        add_handler(NtUserWaitForInputIdle);
        add_handler(NtUserWaitMessage);
        add_handler(NtUserReplyMessage);
        add_handler(NtUserInvalidateRect);
        add_handler(NtUserValidateRect);
        add_handler(NtUserLockWindowUpdate);
        add_handler(NtUserGetUpdateRect);
        add_handler(NtUserGetUpdateRgn);
        add_handler(NtUserUpdateWindow);
        add_handler(NtUserRedrawFrame);
        add_handler(NtUserGetCursorInfo);
        add_handler(NtUserMapVirtualKeyEx);
        add_handler(NtUserSendInput);
        add_handler(NtUserToUnicodeEx);
        add_handler(NtUserSetProcessDpiAwarenessContext);
        add_handler(NtUserGetRawInputDeviceList);
        add_handler(NtUserGetRawInputDeviceInfo);
        add_handler(NtUserGetKeyboardType);
        add_handler(NtUserEnumDisplayDevices);
        add_handler(NtUserEnumDisplaySettings);
        add_handler(NtUserChangeDisplaySettings);
        add_handler(NtUserBuildHwndList);
        add_handler(NtUserEnumDisplayMonitors);
        add_handler(NtUserGetDpiForMonitor);
        add_handler(NtGdiGetCurrentDpiInfo);
        add_handler(NtUserInheritWindowMonitor);
        add_handler(NtUserSetProp);
        add_handler(NtUserSetProp2);
        add_handler(NtUserGetProp);
        add_handler(NtUserGetProp2);
        add_handler(NtUserRemoveProp);
        add_handler(NtUserChangeWindowMessageFilterEx);
        add_handler(NtUserDestroyWindow);
        add_handler(NtQueryInformationByName);
        add_handler(NtUserSetCursor);
        add_handler(NtUserGetCursor);
        add_handler(NtOpenMutant);
        add_handler(NtOpenTimer);
        add_handler(NtCreateTimer);
        add_handler(NtCreateTimer2);
        add_handler(NtSetTimer);
        add_handler(NtSetTimer2);
        add_handler(NtSetTimerEx);
        add_handler(NtCancelTimer);
        add_handler(NtCancelTimer2);
        add_handler(NtQueryTimer);
        add_handler(NtAssociateWaitCompletionPacket);
        add_handler(NtCancelWaitCompletionPacket);
        add_handler(NtSetWnfProcessNotificationEvent);
        add_handler(NtUnsubscribeWnfStateChange);
        add_handler(NtQuerySecurityObject);
        add_handler(NtQueryEvent);
        add_handler(NtRemoveIoCompletionEx);
        add_handler(NtCreateDebugObject);
        add_handler(NtReleaseWorkerFactoryWorker);
        add_handler(NtAlpcCreateSecurityContext);
        add_handler(NtAlpcCreateResourceReserve);
        add_handler(NtAlpcDeleteResourceReserve);
        add_handler(NtAlpcCreatePortSection);
        add_handler(NtAlpcDeletePortSection);
        add_handler(NtAlpcCreateSectionView);
        add_handler(NtAlpcDeleteSectionView);
        add_handler(NtAlpcDeleteSecurityContext);
        add_handler(NtSetSecurityObject);
        add_handler(NtSetInformationDebugObject);
        add_handler(NtRemoveProcessDebug);
        add_handler(NtWaitForDebugEvent);
        add_handler(NtDebugContinue);
        add_handler(NtNotifyChangeDirectoryFileEx);
        add_handler(NtUserGetHDevName);
        add_handler(NtFlushInstructionCache);
        add_handler(NtUserMapDesktopObject);
        add_handler(NtAlpcSetInformation);
        add_handler(NtUserTransformRect);
        add_handler(NtUserSetParent);
        add_handler(NtUserSetWindowPos);
        add_handler(NtUserBeginDeferWindowPos);
        add_handler(NtUserDeferWindowPosAndBand);
        add_handler(NtUserEndDeferWindowPosEx);
        add_handler(NtUserSetForegroundWindow);
        add_handler(NtUserGetForegroundWindow);
        add_handler(NtUserSetFocus);
        add_handler(NtUserZapActiveAndFocus);
        add_handler(NtUserSetWindowLongPtr);
        add_handler(NtUserSetClassLongPtr);
        add_handler(NtUserSetWindowWord);
        add_handler(NtUserSetWindowLong);
        add_handler(NtUserGetAncestor);
        add_handler(NtUserIsTopLevelWindow);
        add_handler(NtUserPostMessage);
        add_handler(NtUserPostThreadMessage);
        add_handler(NtUserRedrawWindow);
        add_handler(NtUserGetCPD);
        add_handler(NtUserSetWindowFNID);
        add_handler(NtUserSetDialogPointer);
        add_handler(NtUserSetDialogSystemMenu);
        add_handler(NtUserSetSysMenu);
        add_handler(NtUserSetSystemMenu);
        add_handler(NtUserSetMsgBox);
        add_handler(NtUserEnableWindow);
        add_handler(NtUserDeleteMenu);
        add_handler(NtUserGetSystemMenu);
        add_handler(NtCallbackReturn);
        add_handler(NtUserPostQuitMessage);
        add_handler(NtUserGetClassIcoCur);
        add_handler(NtUserGetClassInfoEx);
        add_handler(NtUserGetClassName);
        add_handler(NtUserGetDisplayConfigBufferSizes);
        add_handler(NtUserQueryDisplayConfig);
        add_handler(NtUserGetWindowContextHelpId);
        add_handler(NtUserSetWindowContextHelpId);
        add_handler(NtGdiDdDDIEnumAdapters);
        add_handler(NtGdiDdDDIEnumAdapters2);
        add_handler(NtDxgkEnumAdapters3);
        add_handler(NtGdiDdDDIQueryStatistics);
        add_handler(NtDxgkGetProperties);
        add_handler(NtDxgkSetProperties);
        add_handler(NtGdiDdDDICloseAdapter);
        add_handler(NtGdiDdDDISetProcessDeviceRemovalSupport);
        add_handler(NtGdiDdDDIQueryAdapterInfo);
        add_handler(NtGdiDdDDICreateDevice);
        add_handler(NtGdiDdDDISetQueuedLimit);
        add_handler(NtGdiDdDDISetContextInProcessSchedulingPriority);
        add_handler(NtGdiDdDDIMakeResident);
        add_handler(NtGdiDdDDIShareObjects);
        add_handler(NtGdiDdDDICreatePagingQueue);
        add_handler(NtGdiDdDDIDestroyPagingQueue);
        add_handler(NtGdiDdDDICreateContextVirtual);
        add_handler(NtGdiDdDDICreateSynchronizationObject);
        add_handler(NtGdiDdDDIDestroySynchronizationObject);
        add_handler(NtGdiDdDDIOpenSyncObjectFromNtHandle2);
        add_handler(NtGdiDdDDIEscape);
        add_handler(NtGdiDdDDICreateContext);
        add_handler(NtGdiDdDDIRender);
        add_handler(NtGdiDdDDISubmitCommand);
        add_handler(NtGdiDdDDIPresent);
        add_handler(NtGdiDdDDICreateAllocation);
        add_handler(NtGdiDdDDIQueryResourceInfo);
        add_handler(NtGdiDdDDIQueryResourceInfoFromNtHandle);
        add_handler(NtGdiDdDDIOpenResourceFromNtHandle);
        add_handler(NtGdiDdDDIOpenResource);
        add_handler(NtGdiDdDDILock);
        add_handler(NtGdiDdDDIGetDisplayModeList);
        add_handler(NtGdiDdDDIGetSharedPrimaryHandle);
        add_handler(NtGdiDdDDIConfigureSharedResource);
        add_handler(NtGdiDdDDIGetDeviceState);
        add_handler(NtGdiDdDDIMarkDeviceAsError);
        add_handler(NtGdiDdDDIQueryVideoMemoryInfo);
        add_handler(NtGdiDdDDIGetCachedHybridQueryValue);
        add_handler(NtGdiDdDDICacheHybridQueryValue);
        add_handler(NtGdiDdDDINetDispQueryMiracastDisplayDeviceSupport);
        add_handler(NtGdiDdDDIUnlock);
        add_handler(NtGdiDdDDIDestroyAllocation2);
        add_handler(NtGdiDdDDIDestroyAllocation);
        add_handler(NtGdiDdDDIDestroyContext);
        add_handler(NtGdiDdDDIDestroyDevice);
        add_handler(NtGdiDdDDICreateDCFromMemory);
        add_handler(NtGdiDdDDIDestroyDCFromMemory);
        add_handler(NtAllocateLocallyUniqueId);
        add_handler(NtAllocateUuids);
        add_handler(NtUserAllowSetForegroundWindow);
        add_handler(NtGdiOpenDCW);
        add_handler(NtGdiDdDDIOpenAdapterFromLuid);
        add_handler(NtGdiDdDDIOpenAdapterFromHdc);
        add_handler(NtGdiDdDDIWaitForVerticalBlankEvent);
        add_handler(NtGdiDdDDIWaitForSynchronizationObjectFromGpu);
        add_handler(NtGdiDdDDIWaitForSynchronizationObjectFromCpu);
        add_handler(NtGdiDdDDISignalSynchronizationObjectFromGpu);
        add_handler(NtGdiDdDDISignalSynchronizationObjectFromGpu2);
        add_handler(NtGdiDdDDISignalSynchronizationObjectFromCpu);
        add_handler(NtDCompositionGetFrameStatistics);
        add_handler(NtCreateCompositionSurfaceHandle);
        add_handler(NtBindCompositionSurface);
        add_handler(NtUnBindCompositionSurface);
        add_handler(NtNotifyPresentToCompositionSurface);
        add_handler(NtDCompositionCreateChannel);
        add_handler(NtDCompositionDestroyChannel);
        add_handler(NtDCompositionSetChannelConnectionId);
        add_handler(NtDCompositionCommitChannel);
        add_handler(NtDCompositionGetBatchId);
        add_handler(NtDCompositionBoostCompositorClock);
        add_handler(NtUserCreateDCompositionHwndTarget);
        add_handler(NtQueryCompositionSurfaceStatistics);
        add_handler(NtGdiSelectFont);
        add_handler(NtGdiFillRgn);
        add_handler(NtUserInitThreadCoreMessagingIocp2);
        add_handler(NtUserDrainThreadCoreMessagingCompletions2);
        add_handler(NtUserSetTimer);
        add_handler(NtUserSetSystemTimer);
        add_handler(NtUserKillTimer);
        add_handler(NtUserValidateTimerCallback);
        add_handler(NtAllocateReserveObject);
        add_handler(NtUserMsgWaitForMultipleObjectsEx);
        add_handler(NtUserGetQueueStatusReadonly);
        add_handler(NtUserGetQueueStatus);
        add_handler(NtUserThreadMessageQueueAttached);
        add_handler(NtUserScheduleDispatchNotification);
        add_handler(NtGdiExtCreateRegion);
        add_handler(NtUserSetWindowRgn);
        add_handler(NtUserAlterWindowStyle);
        add_handler(NtUserSetActiveWindow);
        add_handler(NtUserCreateAcceleratorTable);
        add_handler(NtUserDestroyAcceleratorTable);
        add_handler(NtUserCopyAcceleratorTable);
        add_handler(NtUserTranslateAccelerator);
        add_handler(NtGdiSetLayout);
        add_handler(NtGdiGetDCObject);
        add_handler(NtUserCreateMenu);
        add_handler(NtUserThunkedMenuItemInfo);
        add_handler(NtUserThunkedMenuInfo);
        add_handler(NtUserIsTouchWindow);
        add_handler(NtUserGetTopLevelWindow);
        add_handler(NtUserCreatePopupMenu);
        add_handler(NtUserSetMenu);
        add_handler(NtUserSetMenuDefaultItem);
        add_handler(NtUserEndMenu);
        add_handler(NtUserRemoveMenu);
        add_handler(NtUserDestroyMenu);
        add_handler(NtUserDrawMenuBar);
        add_handler(NtUserEnableMenuItem);
        add_handler(NtUserCheckMenuItem);
        add_handler(NtUserSetWindowCompositionAttribute);
        add_handler(NtUserGetWindowPlacement);
        add_handler(NtUserGetTitleBarInfo);
        add_handler(NtUserSetWindowPlacement);
        add_handler(NtUserCreateCaret);
        add_handler(NtUserDestroyCaret);
        add_handler(NtUserGetCaretPos);
        add_handler(NtUserSetCaretPos);
        add_handler(NtUserShowCaret);
        add_handler(NtUserHideCaret);
        add_handler(NtUserGetObjectInformation);
        add_handler(NtUserGetWindowDisplayAffinity);
        add_handler(NtUserShowOwnedPopups);
        add_handler(NtUserGetCurrentInputMessageSource);
        add_handler(NtUserQueryWindow);
        add_handler(NtUserSetScrollInfo);
        add_handler(NtUserShowScrollBar);
        add_handler(NtUserTrackMouseEvent);
        add_handler(NtGdiGetOutlineTextMetricsInternalW);
        add_handler(NtGdiSetPixel);
        add_handler(NtGdiGetPixel);
        add_handler(NtGdiCreatePaletteInternal);
        add_handler(NtGdiCreateHalftonePalette);
        add_handler(NtGdiDoPalette);
        add_handler(NtGdiGetNearestPaletteIndex);
        add_handler(NtUserSelectPalette);
        add_handler(NtGdiCreateDIBSection);
        add_handler(NtUserGetKeyNameText);
        add_handler(NtUserWindowFromPoint);
        add_handler(NtUserChildWindowFromPointEx);
        add_handler(NtUserSwapMouseButton);
        add_handler(NtUserGetDoubleClickTime);
        add_handler(NtUserGetCaretBlinkTime);
        add_handler(NtUserSetCaretBlinkTime);
        add_handler(NtUserFlashWindowEx);
        add_handler(NtGdiSetIcmMode);
        add_handler(NtUserGetKeyboardState);
        add_handler(NtUserSetKeyboardState);
        add_handler(NtUserModifyWindowTouchCapability);
        add_handler(NtUserEnableMouseInPointer);
        add_handler(NtUserGetClipboardSequenceNumber);
        add_handler(NtUserOpenClipboard);
        add_handler(NtUserCloseClipboard);
        add_handler(NtUserEmptyClipboard);
        add_handler(NtUserAddClipboardFormatListener);
        add_handler(NtUserRemoveClipboardFormatListener);
        add_handler(NtUserGetClipboardData);
        add_handler(NtUserConvertMemHandle);
        add_handler(NtUserCreateLocalMemHandle);
        add_handler(NtUserSetClipboardData);
        add_handler(NtUserIsClipboardFormatAvailable);
        add_handler(NtUserCountClipboardFormats);
        add_handler(NtUserEnumClipboardFormats);
        add_handler(NtUserGetPriorityClipboardFormat);
        add_handler(NtUserGetClipboardFormatName);
        add_handler(NtUserGetClipboardOwner);
        add_handler(NtUserGetClipboardViewer);
        add_handler(NtUserSetClipboardViewer);
        add_handler(NtUserChangeClipboardChain);
        add_handler(NtUserGetOpenClipboardWindow);
        add_handler(NtUserGetUpdatedClipboardFormats);
        add_handler(NtUserGetProcessDpiAwarenessContext);
        add_handler(NtUserAttachThreadInput);
        add_handler(NtUserRegisterTouchHitTestingWindow);
        add_handler(NtUserRegisterPointerDeviceNotifications);
        add_handler(NtUserActivateKeyboardLayout);
        add_handler(NtUserLoadKeyboardLayoutEx);
        add_handler(NtUserGetGUIThreadInfo);
        add_handler(NtUserGetGuiResources);
        add_handler(NtNotifyChangeDirectoryFile);
        add_handler(NtUserChangeWindowMessageFilter);
        add_handler(NtUserSetWinEventHook);
        add_handler(NtUserUnhookWinEvent);
        add_handler(NtUserQueryInputContext);
        add_handler(NtUserDisableThreadIme);
        add_handler(NtUserGetPointerDevices);
        add_handler(NtUserHwndQueryRedirectionInfo);
        add_handler(NtUserEnableNonClientDpiScaling);
        add_handler(NtUserSetImeHotKey);
        add_handler(NtUserVkKeyScanEx);
        add_handler(NtUserSetLayeredWindowAttributes);
        add_handler(NtUserGetLayeredWindowAttributes);
        add_handler(NtUserSetWindowFeedbackSetting);
        add_handler(NtUserSetGestureConfig);
        add_handler(NtUserUpdateLayeredWindow);
        add_handler(NtUserIsChildWindowDpiMessageEnabled);

#undef add_handler
    }

    void syscall_dispatcher::add_callbacks()
    {
#define add_callback(syscall, completion_state)                                                                                       \
    do                                                                                                                                \
    {                                                                                                                                 \
        this->completion_handlers_[callback_id::syscall] = make_syscall_handler<syscalls::completion_##syscall>();                    \
        syscall_dispatcher::completion_state_factories()[callback_id::syscall] = [] { return std::make_unique<completion_state>(); }; \
    } while (0)

#define add_stateless_callback(syscall)                                                                            \
    do                                                                                                             \
    {                                                                                                              \
        this->completion_handlers_[callback_id::syscall] = make_syscall_handler<syscalls::completion_##syscall>(); \
    } while (0)

        add_stateless_callback(NtUserGetThreadState);
        add_callback(NtUserCreateWindowEx, window_create_state);
        add_callback(NtUserDestroyWindow, window_destroy_state);
        add_callback(NtUserShowWindow, window_show_state);
        add_callback(NtUserSetWindowPos, window_position_state);
        add_callback(NtUserMoveWindow, window_position_state);
        add_callback(NtUserEndDeferWindowPosEx, deferred_window_position_state);
        add_callback(NtUserMessageCall, message_call_state);
        add_callback(NtUserGetComboBoxInfo, message_call_state);
        add_callback(NtUserSetWindowLong, window_style_change_state);
        add_callback(NtUserSetWindowLongPtr, window_style_change_state);
        add_callback(NtUserUpdateWindow, window_update_state);
        add_callback(NtUserSetForegroundWindow, foreground_activation_state);
        add_callback(NtUserSetFocus, focus_change_state);
        add_callback(NtUserEmptyClipboard, clipboard_message_state);
        add_callback(NtUserCloseClipboard, clipboard_message_state);
        add_callback(NtUserGetClipboardData, clipboard_message_state);
        add_callback(NtUserSetClipboardViewer, clipboard_message_state);
        add_stateless_callback(NtUserGetControlBrush);
        add_stateless_callback(NtUserGetControlColor);
        add_stateless_callback(NtUserFillWindow);
        add_callback(NtUserGetMessage, message_retrieval_state);
        add_callback(NtUserPeekMessage, message_retrieval_state);
        add_callback(NtUserCallNextHookEx, hook_call_state);
        add_callback(NtUserCallMsgFilter, hook_call_state);
        add_stateless_callback(NtUserEnumDisplayMonitors);
        add_stateless_callback(NtUserWaitMessage);
        add_stateless_callback(NtUserMsgWaitForMultipleObjectsEx);

#undef add_callback
#undef add_stateless_callback
    }

} // namespace sogen
