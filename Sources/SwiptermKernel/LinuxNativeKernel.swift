import LibSwiptermKernel
import SwiptermKit

public extension LinuxNativeKernel {
    static let swipterm = LinuxNativeKernel(swipterm_native_kernel())
}
