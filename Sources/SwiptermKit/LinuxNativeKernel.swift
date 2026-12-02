public struct LinuxNativeKernel: Hashable, @unchecked Sendable {
    let pointer: OpaquePointer

    package init(_ pointer: UnsafeRawPointer) {
        self.pointer = OpaquePointer(pointer)
    }
}
