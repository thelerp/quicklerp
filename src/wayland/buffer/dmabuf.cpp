#include "dmabuf.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglplatform.h>
#include <GL/gl.h>
#include <fcntl.h>
#include <gbm.h>
#include <libdrm/drm_fourcc.h>
#include <private/qquickwindow_p.h>
#include <private/qrhivulkan_p.h>
#include <qcontainerfwd.h>
#include <qdebug.h>
#include <qdir.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qopenglcontext.h>
#include <qopenglcontext_platform.h>
#include <qopenglfunctions.h>
#include <qopenglshaderprogram.h>
#include <qpair.h>
#include <qquickwindow.h>
#include <qscopeguard.h>
#include <qsgrendererinterface.h>
#include <qsgtexture_platform.h>
#include <qtypes.h>
#include <qvulkanfunctions.h>
#include <qvulkaninstance.h>
#include <qwayland-linux-dmabuf-v1.h>
#include <qwaylandclientextension.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>
#include <vulkan/vulkan_core.h>
#include <wayland-client-protocol.h>
#include <wayland-linux-dmabuf-v1-client-protocol.h>
#include <wayland-util.h>
#include <xf86drm.h>

#include "../../core/logcat.hpp"
#include "../../core/stacklist.hpp"
#include "manager.hpp"
#include "manager_p.hpp"

namespace qs::wayland::buffer::dmabuf {

namespace {

QS_LOGGING_CATEGORY(logDmabuf, "quickshell.wayland.buffer.dmabuf", QtWarningMsg);

LinuxDmabufManager* MANAGER = nullptr; // NOLINT

struct SupportedDrmFormat {
	uint32_t drmFormat;
	VkFormat vkFormat;
};

// XRGB/ARGB intentionally map to the same VK format.
constexpr std::array<SupportedDrmFormat, 11> SUPPORTED_VK_FORMATS = {{
    {.drmFormat = DRM_FORMAT_ARGB8888, .vkFormat = VK_FORMAT_B8G8R8A8_UNORM},
    {.drmFormat = DRM_FORMAT_XRGB8888, .vkFormat = VK_FORMAT_B8G8R8A8_UNORM},
    {.drmFormat = DRM_FORMAT_ABGR8888, .vkFormat = VK_FORMAT_R8G8B8A8_UNORM},
    {.drmFormat = DRM_FORMAT_XBGR8888, .vkFormat = VK_FORMAT_R8G8B8A8_UNORM},
    {.drmFormat = DRM_FORMAT_ARGB2101010, .vkFormat = VK_FORMAT_A2R10G10B10_UNORM_PACK32},
    {.drmFormat = DRM_FORMAT_XRGB2101010, .vkFormat = VK_FORMAT_A2R10G10B10_UNORM_PACK32},
    {.drmFormat = DRM_FORMAT_ABGR2101010, .vkFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32},
    {.drmFormat = DRM_FORMAT_XBGR2101010, .vkFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32},
    {.drmFormat = DRM_FORMAT_ABGR16161616F, .vkFormat = VK_FORMAT_R16G16B16A16_SFLOAT},
    {.drmFormat = DRM_FORMAT_RGB565, .vkFormat = VK_FORMAT_R5G6B5_UNORM_PACK16},
    {.drmFormat = DRM_FORMAT_BGR565, .vkFormat = VK_FORMAT_B5G6R5_UNORM_PACK16},
}};

VkFormat drmFormatToVkFormat(uint32_t drmFormat) {
	const auto* it = std::ranges::find_if(SUPPORTED_VK_FORMATS, [&](const SupportedDrmFormat& f) {
		return f.drmFormat == drmFormat;
	});

	if (it == SUPPORTED_VK_FORMATS.end()) return VK_FORMAT_UNDEFINED;
	return it->vkFormat;
}

bool drmFormatHasAlpha(uint32_t drmFormat) {
	switch (drmFormat) {
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_ABGR16161616F: return true;
	default: return false;
	}
}

template <typename T>
T eglProc(const char* name) {
	auto* proc = reinterpret_cast<T>(eglGetProcAddress(name));
	if (!proc) qCCritical(logDmabuf) << "Failed to look up EGL proc:" << name;
	return proc;
}

} // namespace

QDebug& operator<<(QDebug& debug, const FourCCStr& fourcc) {
	debug << fourcc.cStr();
	return debug;
}

QDebug& operator<<(QDebug& debug, const FourCCModStr& fourcc) {
	debug << fourcc.cStr();
	return debug;
}

QDebug& operator<<(QDebug& debug, const WlDmaBuffer* buffer) {
	auto saver = QDebugStateSaver(debug);
	debug.nospace();

	if (buffer) {
		debug << "WlDmaBuffer(" << static_cast<const void*>(buffer) << ", size=" << buffer->width << 'x'
		      << buffer->height << ", format=" << FourCCStr(buffer->format) << ", modifier=`"
		      << FourCCModStr(buffer->modifier) << "`)";
	} else {
		debug << "WlDmaBuffer(0x0)";
	}

	return debug;
}

GbmDevice::~GbmDevice() {
	qCDebug(logDmabuf) << "Destroying GBM device on render node" << this->renderNode.c_str();
	auto fd = gbm_device_get_fd(this->device);
	gbm_device_destroy(this->device);
	close(fd);

	MANAGER->gbmDevices.removeIf([](const std::weak_ptr<GbmDevice>& d) { return d.expired(); });
}

// Prefer ARGB over XRGB: XRGB has undefined alpha bytes which cause
// transparency artifacts on Vulkan (notably Intel GPUs) since Vulkan
// doesn't auto-fill alpha=1.0 for X formats like EGL does.
void LinuxDmabufFormatSelection::ensureSorted() {
	if (this->sorted) return;
	auto beginIter = this->formats.begin();

	auto argbIter = std::ranges::find_if(this->formats, [](const auto& format) {
		return format.first == DRM_FORMAT_ARGB8888;
	});

	if (argbIter != this->formats.end()) {
		std::swap(*beginIter, *argbIter);
		++beginIter;
	}

	auto xrgbIter = std::ranges::find_if(this->formats, [](const auto& format) {
		return format.first == DRM_FORMAT_XRGB8888;
	});

	if (xrgbIter != this->formats.end()) std::swap(*beginIter, *xrgbIter);

	this->sorted = true;
}

LinuxDmabufFeedback::LinuxDmabufFeedback(::zwp_linux_dmabuf_feedback_v1* feedback)
    : zwp_linux_dmabuf_feedback_v1(feedback) {}

LinuxDmabufFeedback::~LinuxDmabufFeedback() { this->destroy(); }

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_format_table(int32_t fd, uint32_t size) {
	this->formatTableSize = size;

	this->formatTable = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);

	if (this->formatTable == MAP_FAILED) {
		this->formatTable = nullptr;
		qCFatal(logDmabuf) << "Failed to mmap format table.";
	}

	qCDebug(logDmabuf) << "Got format table";
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_main_device(wl_array* device) {
	if (device->size != sizeof(dev_t)) {
		qCFatal(logDmabuf) << "The size of dev_t used by the compositor and quickshell is mismatched. "
		                      "Try recompiling both.";
	}

	this->mainDevice = *reinterpret_cast<dev_t*>(device->data);
	qCDebug(logDmabuf) << "Got main device id" << this->mainDevice;
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_tranche_target_device(wl_array* device) {
	if (device->size != sizeof(dev_t)) {
		qCFatal(logDmabuf) << "The size of dev_t used by the compositor and quickshell is mismatched. "
		                      "Try recompiling both.";
	}

	auto& tranche = this->tranches.emplaceBack();
	tranche.device = *reinterpret_cast<dev_t*>(device->data);
	qCDebug(logDmabuf) << "Got target device id" << this->mainDevice;
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_tranche_flags(uint32_t flags) {
	this->tranches.back().flags = flags;
	qCDebug(logDmabuf) << "Got target device flags" << flags;
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_tranche_formats(wl_array* indices) {
	struct FormatTableEntry {
		uint32_t format;
		uint32_t padding;
		uint64_t modifier;
	};

	static_assert(sizeof(FormatTableEntry) == 16, "Format table entry was not packed to 16 bytes.");

	if (this->formatTable == nullptr) {
		qCFatal(logDmabuf) << "Received tranche formats before format table.";
	}

	auto& tranche = this->tranches.back();

	auto* table = reinterpret_cast<FormatTableEntry*>(this->formatTable);
	auto* indexTable = reinterpret_cast<uint16_t*>(indices->data);
	auto indexTableLength = indices->size / sizeof(uint16_t);

	uint32_t lastFormat = 0;
	LinuxDmabufModifiers* modifiers = nullptr;

	for (uint16_t ti = 0; ti != indexTableLength; ++ti) {
		auto i = indexTable[ti];      // NOLINT
		const auto& entry = table[i]; // NOLINT

		// Compositors usually send a single format's modifiers as a block.
		if (!modifiers || entry.format != lastFormat) {
			lastFormat = entry.format;

			auto modifiersIter = std::ranges::find_if(tranche.formats.formats, [&](const auto& pair) {
				return pair.first == entry.format;
			});

			if (modifiersIter == tranche.formats.formats.end()) {
				tranche.formats.formats.push(qMakePair(entry.format, LinuxDmabufModifiers()));
				modifiers = &(--tranche.formats.formats.end())->second;
			} else {
				modifiers = &modifiersIter->second;
			}
		}

		if (entry.modifier == DRM_FORMAT_MOD_INVALID) {
			modifiers->implicit = true;
		} else {
			modifiers->modifiers.push(entry.modifier);
		}
	}
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_tranche_done() {
	qCDebug(logDmabuf) << "Got tranche end.";
}

void LinuxDmabufFeedback::zwp_linux_dmabuf_feedback_v1_done() {
	qCDebug(logDmabuf) << "Got feedback done.";

	if (this->formatTable) {
		munmap(this->formatTable, this->formatTableSize);
		this->formatTable = nullptr;
	}

	if (logDmabuf().isDebugEnabled()) {
		qCDebug(logDmabuf) << "Dmabuf tranches:";

		for (auto& tranche: this->tranches) {
			qCDebug(logDmabuf) << "  Tranche on device" << tranche.device;

			// will be sorted on first use otherwise
			tranche.formats.ensureSorted();

			for (auto& [format, modifiers]: tranche.formats.formats) {
				qCDebug(logDmabuf) << "    Format" << FourCCStr(format);

				if (modifiers.implicit) {
					qCDebug(logDmabuf) << "      Implicit Modifier";
				}

				for (const auto& modifier: modifiers.modifiers) {
					qCDebug(logDmabuf) << "      Explicit Modifier" << FourCCModStr(modifier);
				}
			}
		}
	}

	// Copy tranches to the manager. If the compositor ever updates
	// our tranches, we'll start from a clean slate.
	MANAGER->tranches = this->tranches;
	this->tranches.clear();

	MANAGER->feedbackDone();
}

LinuxDmabufManager::LinuxDmabufManager(WlBufferManagerPrivate* manager)
    : QWaylandClientExtensionTemplate(5)
    , manager(manager) {
	MANAGER = this;
	this->initialize();

	if (this->isActive()) {
		qCDebug(logDmabuf) << "Requesting default dmabuf feedback...";
		new LinuxDmabufFeedback(this->get_default_feedback());
	}
}

bool LinuxDmabufManager::initRenderFormats(QQuickWindow* window) {
	auto* ri = window->rendererInterface();
	if (ri->graphicsApi() == QSGRendererInterface::Vulkan) {
		return this->initRenderFormatsVk(window);
	} else {
		return this->initRenderFormatsGl(window);
	}
}

bool LinuxDmabufManager::initRenderFormatsGl(QQuickWindow* window) {
	auto* ri = window->rendererInterface();
	auto* context = static_cast<QOpenGLContext*>(
	    ri->getResource(window, QSGRendererInterface::OpenGLContextResource)
	);

	if (!context) {
		qCCritical(logDmabuf) << "Failed to query render formats: No GL context.";
		return false;
	}

	auto* qEglContext = context->nativeInterface<QNativeInterface::QEGLContext>();
	if (!qEglContext) {
		qCCritical(logDmabuf) << "Failed to query render formats: No EGL context.";
		return false;
	}

	auto* display = qEglContext->display();

	static auto* eglQueryDisplayAttribEXT =
	    eglProc<PFNEGLQUERYDISPLAYATTRIBEXTPROC>("eglQueryDisplayAttribEXT");
	static auto* eglQueryDeviceStringEXT =
	    eglProc<PFNEGLQUERYDEVICESTRINGEXTPROC>("eglQueryDeviceStringEXT");
	static auto* eglQueryDmaBufFormatsEXT =
	    eglProc<PFNEGLQUERYDMABUFFORMATSEXTPROC>("eglQueryDmaBufFormatsEXT");
	static auto* eglQueryDmaBufModifiersEXT =
	    eglProc<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
	static auto* glEGLImageTargetTexture2DOES =
	    eglProc<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>("glEGLImageTargetTexture2DOES");

	if (!eglQueryDisplayAttribEXT || !eglQueryDeviceStringEXT || !eglQueryDmaBufFormatsEXT
	    || !eglQueryDmaBufModifiersEXT || !glEGLImageTargetTexture2DOES)
	{
		return false;
	}

	EGLAttrib deviceAttrib = 0;
	if (!eglQueryDisplayAttribEXT(display, EGL_DEVICE_EXT, &deviceAttrib)) {
		qCCritical(logDmabuf) << "Failed to find render device: device display attrib missing.";
		return false;
	}

	auto* dev = reinterpret_cast<EGLDeviceEXT>(deviceAttrib); // NOLINT

	if (const auto* renderNode = eglQueryDeviceStringEXT(dev, EGL_DRM_RENDER_NODE_FILE_EXT)) {
		this->renderNode = renderNode;
	} else if (const auto* primaryNode = eglQueryDeviceStringEXT(dev, EGL_DRM_DEVICE_FILE_EXT)) {
		this->renderNode = primaryNode;
	} else {
		qCCritical(logDmabuf) << "Failed to find render device: no render or primary node found.";
		return false;
	}

	qCDebug(logDmabuf) << "Found render node:" << this->renderNode;

	EGLint numFormats = 0;
	if (!eglQueryDmaBufFormatsEXT(display, 0, nullptr, &numFormats)) {
		qCCritical(logDmabuf) << "Failed to query render formats: eglQueryDmaBufFormatsEXT failed.";
		return false;
	}

	if (numFormats == 0) {
		qCCritical(logDmabuf) << "Failed to query render formats: zero formats.";
		return false;
	}

	auto formats = std::vector<EGLint>(numFormats);
	if (!eglQueryDmaBufFormatsEXT(display, numFormats, formats.data(), &numFormats)) {
		qCCritical(logDmabuf) << "Failed to query render formats: eglQueryDmaBufFormatsEXT failed.";
		return false;
	}

	qCDebug(logDmabuf) << "Render formats:";
	for (auto format: formats) {
		qCDebug(logDmabuf) << "  Format" << FourCCStr(format);
		qCDebug(logDmabuf) << "    Implicit Modifier";

		EGLint numModifiers = 0;
		if (!eglQueryDmaBufModifiersEXT(display, format, 0, nullptr, nullptr, &numModifiers)) {
			qCCritical(logDmabuf) << "Failed to query render formats: eglQueryDmaBufModifiersEXT failed.";
			return false;
		}

		auto modifiers = std::vector<EGLuint64KHR>(numModifiers);
		auto externalOnly = std::vector<EGLBoolean>(numModifiers);
		if (!eglQueryDmaBufModifiersEXT(
		        display,
		        format,
		        numModifiers,
		        modifiers.data(),
		        externalOnly.data(),
		        &numModifiers
		    ))
		{
			qCCritical(logDmabuf) << "Failed to query render formats: eglQueryDmaBufModifiersEXT failed.";
			return false;
		}

		LinuxDmabufModifiers mods;
		for (size_t i = 0; i != modifiers.size(); ++i) {
			// External-only modifiers are required for some MGPU cases (usually involving nvidia).
			// The work has not been done to support importing these, so they'll fall back to SHM.
			auto external = externalOnly[i] == EGL_TRUE;
			auto modifier = modifiers[i];

			if (external) {
				qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(modifier)
				                   << "(external / skipped)";
			} else {
				qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(modifier);
				mods.modifiers.push(modifier);
			}
		}

		// It seems like EGL always supports implicit modifiers, however they don't work across GPUs so
		// renderdev must be checked to match the tranche.
		mods.implicit = true;

		this->renderFormats.formats.push(qMakePair(format, mods));
	}

	return true;
}

bool LinuxDmabufManager::initRenderFormatsVk(QQuickWindow* window) {
	auto* ri = window->rendererInterface();
	auto* vkInst = window->vulkanInstance();

	if (!vkInst) {
		qCCritical(logDmabuf) << "Failed to query render formats: no QVulkanInstance.";
		return false;
	}

	auto* vkDevicePtr =
	    static_cast<VkDevice*>(ri->getResource(window, QSGRendererInterface::DeviceResource));
	auto* vkPhysDevicePtr = static_cast<VkPhysicalDevice*>(
	    ri->getResource(window, QSGRendererInterface::PhysicalDeviceResource)
	);

	if (!vkDevicePtr || !vkPhysDevicePtr) {
		qCCritical(logDmabuf) << "Failed to query render formats: could not get Vulkan device.";
		return false;
	}

	auto* physDevice = *vkPhysDevicePtr;
	auto* instFuncs = vkInst->functions();

	auto drmProps = VkPhysicalDeviceDrmPropertiesEXT {};
	drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;

	auto props2 = VkPhysicalDeviceProperties2 {
	    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
	    .pNext = &drmProps,
	    .properties = {}
	};

	instFuncs->vkGetPhysicalDeviceProperties2(physDevice, &props2);

	auto devDri = QDir("/dev/dri");
	auto entries = devDri.entryList(QDir::System);
	auto findNode = [&](uint32_t maj, uint32_t min) -> QString {
		for (const QString& file: entries) {
			auto path = devDri.filePath(file);
			struct stat st = {};
			if (::stat(path.toLocal8Bit().constData(), &st) != 0) continue;
			if (major(st.st_rdev) == maj && minor(st.st_rdev) == min) {
				return path;
			}
		}
		return {};
	};

	QString node;
	if (drmProps.hasRender) node = findNode(drmProps.renderMajor, drmProps.renderMinor);
	else if (drmProps.hasPrimary) {
		node = findNode(drmProps.primaryMajor, drmProps.primaryMinor);
	}

	if (!node.isEmpty()) {
		this->renderNode = node.toLocal8Bit();
		qCDebug(logDmabuf) << "Found render node:" << this->renderNode;
	}

	qCDebug(logDmabuf) << "Render formats:";
	for (const auto& format: SUPPORTED_VK_FORMATS) {
		auto modList = VkDrmFormatModifierPropertiesListEXT {
		    .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
		    .pNext = nullptr,
		    .drmFormatModifierCount = 0,
		    .pDrmFormatModifierProperties = nullptr,
		};

		auto props2 = VkFormatProperties2 {
		    .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
		    .pNext = &modList,
		    .formatProperties = {},
		};

		instFuncs->vkGetPhysicalDeviceFormatProperties2(physDevice, format.vkFormat, &props2);
		if (modList.drmFormatModifierCount == 0) continue;

		auto vkMods = std::vector<VkDrmFormatModifierPropertiesEXT>(modList.drmFormatModifierCount);
		modList.pDrmFormatModifierProperties = vkMods.data();

		instFuncs->vkGetPhysicalDeviceFormatProperties2(physDevice, format.vkFormat, &props2);

		qCDebug(logDmabuf) << "  Format" << FourCCStr(format.drmFormat);

		LinuxDmabufModifiers mods;
		for (const auto& m: vkMods) {
			auto modInfo = VkPhysicalDeviceImageDrmFormatModifierInfoEXT {
			    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
			    .pNext = nullptr,
			    .drmFormatModifier = m.drmFormatModifier,
			    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
			    .queueFamilyIndexCount = 0,
			    .pQueueFamilyIndices = nullptr,
			};

			auto info = VkPhysicalDeviceImageFormatInfo2 {
			    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
			    .pNext = &modInfo,
			    .format = format.vkFormat,
			    .type = VK_IMAGE_TYPE_2D,
			    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
			    .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
			    .flags = {},
			};

			auto props = VkImageFormatProperties2 {
			    .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
			    .pNext = nullptr,
			    .imageFormatProperties = {},
			};

			auto r = instFuncs->vkGetPhysicalDeviceImageFormatProperties2(physDevice, &info, &props);
			if (r == VK_SUCCESS) {
				qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(m.drmFormatModifier);
				mods.modifiers.push(m.drmFormatModifier);
			} else if (r == VK_ERROR_FORMAT_NOT_SUPPORTED) {
				qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(m.drmFormatModifier)
				                   << "(not usable)";
			} else {
				qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(m.drmFormatModifier)
				                   << "(unknown error)";
			}
		}

		if (mods.modifiers.isEmpty()) continue;

		// We don't enable implicit modifiers because they seem to be broken in our current impl.
		this->renderFormats.formats.push(qMakePair(format.drmFormat, mods));
	}

	return true;
}

void LinuxDmabufManager::feedbackDone() { this->manager->dmabufReady(); }

std::shared_ptr<GbmDevice> LinuxDmabufManager::getGbmDevice(dev_t handle) {
	for (const auto& weak: this->gbmDevices) {
		auto shared = weak.lock();
		if (shared->handle == handle) {
			qCDebug(logDmabuf) << "Used existing GBM device on render node" << shared->renderNode.c_str();
			return shared;
		}
	}

	drmDevice* drmDev = nullptr;
	if (auto error = drmGetDeviceFromDevId(handle, 0, &drmDev); error != 0) {
		qCWarning(logDmabuf) << "Failed to get drm device information from handle:"
		                     << qt_error_string(error);
		return nullptr;
	}

	auto freeDrmDev = qScopeGuard([&] { drmFreeDevice(&drmDev); });

	std::string renderNodeStorage;
	if (drmDev->available_nodes & (1 << DRM_NODE_RENDER)) {
		renderNodeStorage = drmDev->nodes[DRM_NODE_RENDER]; // NOLINT
	} else if (drmDev->available_nodes & (1 << DRM_NODE_PRIMARY)) {
		renderNodeStorage = drmDev->nodes[DRM_NODE_PRIMARY]; // NOLINT
	} else {
		qCDebug(logDmabuf) << "Cannot create GBM device: DRM device does not have render node.";
		return nullptr;
	}

	for (const auto& weak: this->gbmDevices) {
		auto shared = weak.lock();
		if (shared->renderNode == renderNodeStorage) {
			qCDebug(logDmabuf) << "Used existing GBM device on render node" << renderNodeStorage.c_str();
			return shared;
		}
	}

	auto fd = open(renderNodeStorage.c_str(), O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		qCDebug(logDmabuf) << "Could not open render node" << renderNodeStorage.c_str() << ":"
		                   << qt_error_string(fd);
		return nullptr;
	}

	auto* device = gbm_create_device(fd);

	if (!device) {
		qCDebug(logDmabuf) << "Failed to create GBM device from render node"
		                   << renderNodeStorage.c_str();
		close(fd);
		return nullptr;
	}

	qCDebug(logDmabuf) << "Created GBM device on render node" << renderNodeStorage.c_str();

	auto shared = std::make_shared<GbmDevice>(handle, std::move(renderNodeStorage), device);
	this->gbmDevices.push_back(shared);
	return shared;
}

WlBuffer* LinuxDmabufManager::createDmabuf(const WlBufferRequest& request) {
	for (auto& tranche: this->tranches) {
		if (request.dmabuf.device != 0 && tranche.device != request.dmabuf.device) {
			continue;
		}

		LinuxDmabufFormatSelection formats;
		for (const auto& requestFormat: request.dmabuf.formats) {
			for (const auto& [renderFormat, renderFormatModifiers]: this->renderFormats.formats) {
				if (renderFormat != requestFormat.format) continue;

				if (!requestFormat.modifiers.isEmpty()) {
					LinuxDmabufModifiers mods;
					mods.implicit = requestFormat.implicit && renderFormatModifiers.implicit;

					for (auto mod: requestFormat.modifiers) {
						for (auto renderMod: renderFormatModifiers.modifiers) {
							if (mod != renderMod) continue;
							mods.modifiers.push(mod);
							break;
						}
					}

					if (mods.implicit || !mods.modifiers.isEmpty()) {
						formats.formats.push(qMakePair(requestFormat.format, mods));
					}
				} else {
					for (const auto& [trancheFormat, trancheMods]: tranche.formats.formats) {
						if (trancheFormat != requestFormat.format) continue;

						LinuxDmabufModifiers mods;
						mods.implicit = trancheMods.implicit && renderFormatModifiers.implicit;

						for (auto mod: trancheMods.modifiers) {
							for (auto renderMod: renderFormatModifiers.modifiers) {
								if (mod != renderMod) continue;
								mods.modifiers.push(mod);
								break;
							}
						}

						if (mods.implicit || !mods.modifiers.isEmpty()) {
							formats.formats.push(qMakePair(trancheFormat, mods));
						}

						break;
					}
				}

				break;
			}
		}

		if (logDmabuf().isDebugEnabled()) {
			qCDebug(logDmabuf) << "Usable formats on device" << tranche.device;

			// will be sorted on first use otherwise
			formats.ensureSorted();

			for (auto& [format, modifiers]: formats.formats) {
				qCDebug(logDmabuf) << "  Format" << FourCCStr(format);

				if (modifiers.implicit) {
					qCDebug(logDmabuf) << "    Implicit Modifier";
				}

				for (const auto& modifier: modifiers.modifiers) {
					qCDebug(logDmabuf) << "    Explicit Modifier" << FourCCModStr(modifier);
				}
			}
		}

		if (formats.formats.isEmpty()) continue;
		formats.ensureSorted();

		auto gbmDevice = this->getGbmDevice(tranche.device);

		if (!gbmDevice) {
			qCWarning(logDmabuf) << "Hit unusable tranche device while trying to create dmabuf.";
			continue;
		}

		for (const auto& [format, modifiers]: formats.formats) {
			if (auto* buf =
			        this->createDmabuf(gbmDevice, format, modifiers, request.width, request.height))
			{
				return buf;
			}
		}
	}

	qCWarning(logDmabuf) << "Unable to create dmabuf for request: No matching formats.";
	return nullptr;
}

WlBuffer* LinuxDmabufManager::createDmabuf(
    const std::shared_ptr<GbmDevice>& device,
    uint32_t format,
    const LinuxDmabufModifiers& modifiers,
    uint32_t width,
    uint32_t height
) {
	auto buffer = std::unique_ptr<WlDmaBuffer>(new WlDmaBuffer());
	auto& bo = buffer->bo;

	const uint32_t flags = GBM_BO_USE_RENDERING;

	if (modifiers.modifiers.isEmpty()) {
		if (!modifiers.implicit) {
			qCritical(
			    logDmabuf
			) << "Failed to create gbm_bo: format supports no implicit OR explicit modifiers.";
			return nullptr;
		}

		if (device->renderNode != this->renderNode) {
			qCritical(logDmabuf) << "Failed to create gbm_bo: format supports only implicit modifier "
			                        "which does not work across GPUs.";
			return nullptr;
		}

		qCDebug(logDmabuf) << "Creating gbm_bo without modifiers...";
		buffer->usedImplicitModifier = true;
		bo = gbm_bo_create(device->device, width, height, format, flags);
	} else {
		qCDebug(logDmabuf) << "Creating gbm_bo with modifiers...";

		STACKLIST_VLA_VIEW(uint64_t, modifiers.modifiers, modifiersData);

		bo = gbm_bo_create_with_modifiers2(
		    device->device,
		    width,
		    height,
		    format,
		    modifiersData,
		    modifiers.modifiers.length(),
		    flags
		);
	}

	if (!bo) {
		qCritical(logDmabuf) << "Failed to create gbm_bo.";
		return nullptr;
	}

	buffer->planeCount = gbm_bo_get_plane_count(bo);
	buffer->planes = new WlDmaBuffer::Plane[buffer->planeCount]();
	buffer->modifier = gbm_bo_get_modifier(bo);

	auto params = QtWayland::zwp_linux_buffer_params_v1(this->create_params());

	for (auto i = 0; i < buffer->planeCount; ++i) {
		auto& plane = buffer->planes[i]; // NOLINT
		plane.fd = gbm_bo_get_fd_for_plane(bo, i);

		if (plane.fd < 0) {
			qCritical(logDmabuf) << "Failed to get gbm_bo fd for plane" << i << qt_error_string(plane.fd);
			params.destroy();
			return nullptr;
		}

		plane.stride = gbm_bo_get_stride_for_plane(bo, i);
		plane.offset = gbm_bo_get_offset(bo, i);

		params.add(
		    plane.fd,
		    i,
		    plane.offset,
		    plane.stride,
		    buffer->modifier >> 32,
		    buffer->modifier & 0xffffffff
		);
	}

	buffer->mBuffer =
	    params.create_immed(static_cast<int32_t>(width), static_cast<int32_t>(height), format, 0);
	params.destroy();

	buffer->device = device;
	buffer->width = width;
	buffer->height = height;
	buffer->format = format;

	qCDebug(logDmabuf) << "Created dmabuf" << buffer.get();
	return buffer.release();
}

WlDmaBuffer::WlDmaBuffer(WlDmaBuffer&& other) noexcept
    : device(std::move(other.device))
    , bo(other.bo)
    , mBuffer(other.mBuffer)
    , planes(other.planes) {
	other.mBuffer = nullptr;
	other.bo = nullptr;
	other.planeCount = 0;
}

WlDmaBuffer& WlDmaBuffer::operator=(WlDmaBuffer&& other) noexcept {
	this->~WlDmaBuffer();
	new (this) WlDmaBuffer(std::move(other));
	return *this;
}

WlDmaBuffer::~WlDmaBuffer() {
	if (this->mBuffer) {
		wl_buffer_destroy(this->mBuffer);
	}

	if (this->bo) {
		gbm_bo_destroy(this->bo);
		qCDebug(logDmabuf) << "Destroyed" << this << "freeing bo" << this->bo;
	}

	for (auto i = 0; i < this->planeCount; ++i) {
		const auto& plane = this->planes[i]; // NOLINT
		if (plane.fd) close(plane.fd);
	}

	delete[] this->planes;
}

bool WlDmaBuffer::isCompatible(const WlBufferRequest& request) const {
	if (request.width != this->width || request.height != this->height) return false;

	auto matchingFormat = std::ranges::find_if(request.dmabuf.formats, [this](const auto& format) {
		if (format.format != this->format) return false;
		return format.format == this->format
		    && (format.modifiers.isEmpty() || (format.implicit && this->usedImplicitModifier)
		        || std::ranges::find(format.modifiers, this->modifier) != format.modifiers.end());
	});

	return matchingFormat != request.dmabuf.formats.end();
}

WlBufferQSGTexture* WlDmaBuffer::createQsgTexture(QQuickWindow* window) const {
	auto* ri = window->rendererInterface();
	if (ri && ri->graphicsApi() == QSGRendererInterface::Vulkan) {
		return this->createQsgTextureVulkan(window);
	}

	return this->createQsgTextureGl(window);
}

namespace {

bool isOpaqueDrmFormat(uint32_t format) {
	switch (format) {
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_RGBX8888:
	case DRM_FORMAT_BGRX8888:
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_RGBX1010102:
	case DRM_FORMAT_BGRX1010102:
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888: return true;
	default: return false;
	}
}

bool readTextureViaBlit(
    QOpenGLFunctions* gl,
    GLuint srcTex,
    const QSize& srcSize,
    const QRect& bufRect,
    QImage& out
) {
	GLuint dstTex = 0;
	GLuint dstFbo = 0;
	gl->glGenTextures(1, &dstTex);
	gl->glGenFramebuffers(1, &dstFbo);

	auto cleanup = qScopeGuard([&] {
		if (dstFbo) gl->glDeleteFramebuffers(1, &dstFbo);
		if (dstTex) gl->glDeleteTextures(1, &dstTex);
	});

	gl->glBindTexture(GL_TEXTURE_2D, dstTex);
	gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gl->glTexImage2D(
	    GL_TEXTURE_2D,
	    0,
	    GL_RGBA,
	    bufRect.width(),
	    bufRect.height(),
	    0,
	    GL_RGBA,
	    GL_UNSIGNED_BYTE,
	    nullptr
	);

	gl->glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
	gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dstTex, 0);
	if (gl->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		return false;
	}

	QOpenGLShaderProgram prog;
	static constexpr const char* kVert = R"(
		attribute vec2 aPos;
		attribute vec2 aUv;
		varying vec2 vUv;
		void main() {
			vUv = aUv;
			gl_Position = vec4(aPos, 0.0, 1.0);
		}
	)";
	static constexpr const char* kFrag = R"(
		uniform sampler2D uTex;
		varying vec2 vUv;
		void main() {
			gl_FragColor = texture2D(uTex, vUv);
		}
	)";
	if (!prog.addShaderFromSourceCode(QOpenGLShader::Vertex, kVert)
	    || !prog.addShaderFromSourceCode(QOpenGLShader::Fragment, kFrag) || !prog.link())
	{
		return false;
	}

	GLint prevViewport[4] = {0, 0, 0, 0};
	GLint prevProg = 0;
	GLint prevActiveTex = GL_TEXTURE0;
	GLboolean prevBlend = GL_FALSE;
	GLboolean prevScissor = GL_FALSE;
	GLboolean prevDepth = GL_FALSE;
	GLboolean prevCull = GL_FALSE;
	gl->glGetIntegerv(GL_VIEWPORT, prevViewport);
	gl->glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
	gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
	prevBlend = gl->glIsEnabled(GL_BLEND);
	prevScissor = gl->glIsEnabled(GL_SCISSOR_TEST);
	prevDepth = gl->glIsEnabled(GL_DEPTH_TEST);
	prevCull = gl->glIsEnabled(GL_CULL_FACE);

	auto restoreState = qScopeGuard([&] {
		gl->glUseProgram(static_cast<GLuint>(prevProg));
		gl->glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
		gl->glActiveTexture(static_cast<GLenum>(prevActiveTex));
		if (prevBlend) gl->glEnable(GL_BLEND);
		else gl->glDisable(GL_BLEND);
		if (prevScissor) gl->glEnable(GL_SCISSOR_TEST);
		else gl->glDisable(GL_SCISSOR_TEST);
		if (prevDepth) gl->glEnable(GL_DEPTH_TEST);
		else gl->glDisable(GL_DEPTH_TEST);
		if (prevCull) gl->glEnable(GL_CULL_FACE);
		else gl->glDisable(GL_CULL_FACE);
	});

	gl->glDisable(GL_BLEND);
	gl->glDisable(GL_SCISSOR_TEST);
	gl->glDisable(GL_DEPTH_TEST);
	gl->glDisable(GL_CULL_FACE);
	gl->glViewport(0, 0, bufRect.width(), bufRect.height());

	const float u0 = static_cast<float>(bufRect.x()) / static_cast<float>(srcSize.width());
	const float v0 = static_cast<float>(bufRect.y()) / static_cast<float>(srcSize.height());
	const float u1 =
	    static_cast<float>(bufRect.x() + bufRect.width()) / static_cast<float>(srcSize.width());
	const float v1 =
	    static_cast<float>(bufRect.y() + bufRect.height()) / static_cast<float>(srcSize.height());

	const GLfloat pos[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
	const GLfloat uv[8] = {u0, v0, u1, v0, u0, v1, u1, v1};

	prog.bind();
	gl->glActiveTexture(GL_TEXTURE0);
	gl->glBindTexture(GL_TEXTURE_2D, srcTex);
	gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	prog.setUniformValue("uTex", 0);

	const int posLoc = prog.attributeLocation("aPos");
	const int uvLoc = prog.attributeLocation("aUv");
	gl->glEnableVertexAttribArray(static_cast<GLuint>(posLoc));
	gl->glEnableVertexAttribArray(static_cast<GLuint>(uvLoc));
	gl->glVertexAttribPointer(static_cast<GLuint>(posLoc), 2, GL_FLOAT, GL_FALSE, 0, pos);
	gl->glVertexAttribPointer(static_cast<GLuint>(uvLoc), 2, GL_FLOAT, GL_FALSE, 0, uv);
	gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	gl->glDisableVertexAttribArray(static_cast<GLuint>(posLoc));
	gl->glDisableVertexAttribArray(static_cast<GLuint>(uvLoc));

	gl->glReadPixels(0, 0, bufRect.width(), bufRect.height(), GL_RGBA, GL_UNSIGNED_BYTE, out.bits());
	return gl->glGetError() == GL_NO_ERROR;
}

} // namespace

EGLImage WlDmaBuffer::createEglImage(EGLDisplay display) const {
	// Ref https://github.com/hyprwm/hyprlock/blob/da1d076d849fc0f298c1d287bddd04802bf7d0f9/src/renderer/Screencopy.cpp#L194
	struct AttribNameSet {
		EGLAttrib fd;
		EGLAttrib offset;
		EGLAttrib pitch;
		EGLAttrib modlo;
		EGLAttrib modhi;
	};

	static auto attribNames = std::array<AttribNameSet, 4> {
	    AttribNameSet {
	        .fd = EGL_DMA_BUF_PLANE0_FD_EXT,
	        .offset = EGL_DMA_BUF_PLANE0_OFFSET_EXT,
	        .pitch = EGL_DMA_BUF_PLANE0_PITCH_EXT,
	        .modlo = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
	        .modhi = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
	    },
	    AttribNameSet {
	        .fd = EGL_DMA_BUF_PLANE1_FD_EXT,
	        .offset = EGL_DMA_BUF_PLANE1_OFFSET_EXT,
	        .pitch = EGL_DMA_BUF_PLANE1_PITCH_EXT,
	        .modlo = EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
	        .modhi = EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT
	    },
	    AttribNameSet {
	        .fd = EGL_DMA_BUF_PLANE2_FD_EXT,
	        .offset = EGL_DMA_BUF_PLANE2_OFFSET_EXT,
	        .pitch = EGL_DMA_BUF_PLANE2_PITCH_EXT,
	        .modlo = EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
	        .modhi = EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT
	    },
	    AttribNameSet {
	        .fd = EGL_DMA_BUF_PLANE3_FD_EXT,
	        .offset = EGL_DMA_BUF_PLANE3_OFFSET_EXT,
	        .pitch = EGL_DMA_BUF_PLANE3_PITCH_EXT,
	        .modlo = EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
	        .modhi = EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT
	    }
	};

	// clang-format off
	auto attribs = std::vector<EGLAttrib> {
		EGL_WIDTH, this->width,
		EGL_HEIGHT, this->height,
		EGL_LINUX_DRM_FOURCC_EXT, this->format,
	};
	// clang-format on

	if (this->planeCount > 4) {
		qCWarning(logDmabuf) << "Could not create EGL attrib array with more than 4 planes. Count:"
		                     << this->planeCount;
		return EGL_NO_IMAGE;
	}

	for (auto i = 0; i != this->planeCount; i++) {
		const auto& names = attribNames[i];
		const auto& plane = this->planes[i]; // NOLINT

		// clang-format off
		attribs.insert(attribs.end(), {
		    names.fd, plane.fd,
		    names.offset, plane.offset,
		    names.pitch, plane.stride,
		});
		// clang-format on

		// clang-format off
		if (this->modifier != DRM_FORMAT_MOD_INVALID) {
			attribs.insert(attribs.end(), {
			    names.modlo, static_cast<EGLAttrib>(this->modifier & 0xFFFFFFFF),
			    names.modhi, static_cast<EGLAttrib>(this->modifier >> 32),
			});
		}
		// clang-format on
	}

	attribs.emplace_back(EGL_NONE);

	auto* eglImage =
	    eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs.data());

	if (eglImage == EGL_NO_IMAGE) {
		qCWarning(logDmabuf) << "Failed to create EGL image, error:" << Qt::hex << eglGetError();
	}
	return eglImage;
}

QImage WlDmaBuffer::readImage(const QRect& cropRect) const {
	const QSize bufSize = this->size();
	const QRect bufRect = mapDisplayRectToBuffer(cropRect, bufSize, this->transform);
	if (bufRect.isEmpty()) return {};

	static auto* glEGLImageTargetTexture2DOES = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
	    eglGetProcAddress("glEGLImageTargetTexture2DOES")
	);
	if (!glEGLImageTargetTexture2DOES) {
		qCWarning(logDmabuf) << "Failed to read WlDmaBuffer: glEGLImageTargetTexture2DOES is missing.";
		return {};
	}

	auto* context = QOpenGLContext::currentContext();
	if (!context) {
		qCWarning(logDmabuf) << "Failed to read WlDmaBuffer: No current GL context.";
		return {};
	}

	auto* qEglContext = context->nativeInterface<QNativeInterface::QEGLContext>();
	if (!qEglContext) {
		qCWarning(logDmabuf) << "Failed to read WlDmaBuffer: No EGL context.";
		return {};
	}

	auto* display = qEglContext->display();
	if (!display || display == EGL_NO_DISPLAY) {
		qCWarning(logDmabuf) << "Failed to read WlDmaBuffer: No EGL display.";
		return {};
	}

	auto* eglImage = this->createEglImage(display);
	if (eglImage == EGL_NO_IMAGE) return {};

	auto* gl = context->functions();

	GLint prevFbo = 0;
	GLint prevTex = 0;
	GLint prevPackAlign = 4;
	GLint prevPackRowLen = 0;
	const bool hasPackRowLength = !context->isOpenGLES() || context->format().majorVersion() >= 3;
	constexpr GLenum kPackRowLength = 0x0D02; // GL_PACK_ROW_LENGTH
	gl->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
	gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
	gl->glGetIntegerv(GL_PACK_ALIGNMENT, &prevPackAlign);
	if (hasPackRowLength) gl->glGetIntegerv(kPackRowLength, &prevPackRowLen);

	GLuint glTexture = 0;
	GLuint fbo = 0;
	auto cleanup = qScopeGuard([&] {
		gl->glPixelStorei(GL_PACK_ALIGNMENT, prevPackAlign);
		if (hasPackRowLength) gl->glPixelStorei(kPackRowLength, prevPackRowLen);
		gl->glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
		gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
		if (fbo) gl->glDeleteFramebuffers(1, &fbo);
		if (glTexture) gl->glDeleteTextures(1, &glTexture);
		eglDestroyImage(display, eglImage);
	});

	gl->glGenTextures(1, &glTexture);
	gl->glBindTexture(GL_TEXTURE_2D, glTexture);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, eglImage);

	const auto imgFmt =
	    isOpaqueDrmFormat(this->format) ? QImage::Format_RGBX8888 : QImage::Format_RGBA8888;
	QImage raw(bufRect.size(), imgFmt);
	if (raw.isNull()) return {};

	gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
	if (hasPackRowLength) gl->glPixelStorei(kPackRowLength, 0);

	gl->glGenFramebuffers(1, &fbo);
	gl->glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glTexture, 0);

	bool ok = false;
	if (gl->glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
		while (gl->glGetError() != GL_NO_ERROR) {}
		gl->glReadPixels(
		    bufRect.x(),
		    bufRect.y(),
		    bufRect.width(),
		    bufRect.height(),
		    GL_RGBA,
		    GL_UNSIGNED_BYTE,
		    raw.bits()
		);
		ok = (gl->glGetError() == GL_NO_ERROR);
	}

	if (!ok) {
		ok = readTextureViaBlit(gl, glTexture, bufSize, bufRect, raw);
	}

	if (!ok) {
		qCWarning(logDmabuf) << "Failed to read pixels from WlDmaBuffer" << this;
		return {};
	}

	return applyBufferTransform(raw, this->transform);
}

WlBufferQSGTexture* WlDmaBuffer::createQsgTextureGl(QQuickWindow* window) const {
	static auto* glEGLImageTargetTexture2DOES = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
	    eglGetProcAddress("glEGLImageTargetTexture2DOES")
	);

	if (!glEGLImageTargetTexture2DOES) {
		qCWarning(logDmabuf) << "Failed to create QSG texture from WlDmaBuffer: "
		                        "glEGLImageTargetTexture2DOES is missing.";
		return nullptr;
	}

	auto* context = QOpenGLContext::currentContext();
	if (!context) {
		qCWarning(logDmabuf) << "Failed to create QSG texture from WlDmaBuffer: No GL context.";
		return nullptr;
	}

	auto* qEglContext = context->nativeInterface<QNativeInterface::QEGLContext>();
	if (!qEglContext) {
		qCWarning(logDmabuf) << "Failed to create QSG texture from WlDmaBuffer: No EGL context.";
		return nullptr;
	}

	auto* display = qEglContext->display();
	if (!display || display == EGL_NO_DISPLAY) {
		qCWarning(logDmabuf) << "Failed to create QSG texture from WlDmaBuffer: No EGL display.";
		return nullptr;
	}

	auto* eglImage = this->createEglImage(display);
	if (eglImage == EGL_NO_IMAGE) return nullptr;

	window->beginExternalCommands();
	GLuint glTexture = 0;
	glGenTextures(1, &glTexture);

	glBindTexture(GL_TEXTURE_2D, glTexture);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, eglImage);
	glBindTexture(GL_TEXTURE_2D, 0);
	window->endExternalCommands();

	auto* qsgTexture = QNativeInterface::QSGOpenGLTexture::fromNative(
	    glTexture,
	    window,
	    QSize(static_cast<int>(this->width), static_cast<int>(this->height))
	);

	if (!qsgTexture) {
		qCWarning(logDmabuf) << "Failed to wrap native GL texture into QSGTexture.";
		if (glTexture) glDeleteTextures(1, &glTexture);
		eglDestroyImage(display, eglImage);
		return nullptr;
	}

	auto* tex = new WlDmaBufferQSGTexture(display, eglImage, glTexture, qsgTexture);
	qCDebug(logDmabuf) << "Created WlDmaBufferQSGTexture" << tex << "from" << this;
	return tex;
}

WlBufferQSGTexture* WlDmaBuffer::createQsgTextureVulkan(QQuickWindow* window) const {
	auto* ri = window->rendererInterface();
	auto* vkInst = window->vulkanInstance();

	if (!vkInst) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: no QVulkanInstance.";
		return nullptr;
	}

	auto* vkDevicePtr =
	    static_cast<VkDevice*>(ri->getResource(window, QSGRendererInterface::DeviceResource));
	auto* vkPhysDevicePtr = static_cast<VkPhysicalDevice*>(
	    ri->getResource(window, QSGRendererInterface::PhysicalDeviceResource)
	);

	if (!vkDevicePtr || !vkPhysDevicePtr) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: could not get Vulkan device.";
		return nullptr;
	}

	VkDevice device = *vkDevicePtr;
	VkPhysicalDevice physDevice = *vkPhysDevicePtr;

	auto* devFuncs = vkInst->deviceFunctions(device);
	auto* instFuncs = vkInst->functions();

	if (!devFuncs || !instFuncs) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: "
		                        "could not get Vulkan functions.";
		return nullptr;
	}

	auto getMemoryFdPropertiesKHR = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
	    instFuncs->vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR")
	);

	if (!getMemoryFdPropertiesKHR) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: "
		                        "vkGetMemoryFdPropertiesKHR not available. "
		                        "Missing VK_KHR_external_memory_fd extension.";
		return nullptr;
	}

	const VkFormat vkFormat = drmFormatToVkFormat(this->format);
	if (vkFormat == VK_FORMAT_UNDEFINED) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: unsupported DRM format"
		                     << FourCCStr(this->format);
		return nullptr;
	}

	if (this->planeCount > 4) {
		qCWarning(logDmabuf) << "Failed to create Vulkan QSG texture: too many planes"
		                     << this->planeCount;
		return nullptr;
	}

	std::array<VkSubresourceLayout, 4> planeLayouts = {};
	for (int i = 0; i < this->planeCount; ++i) {
		planeLayouts[i].offset = this->planes[i].offset;   // NOLINT
		planeLayouts[i].rowPitch = this->planes[i].stride; // NOLINT
		planeLayouts[i].size = 0;
		planeLayouts[i].arrayPitch = 0;
		planeLayouts[i].depthPitch = 0;
	}

	const bool useModifier = this->modifier != DRM_FORMAT_MOD_INVALID;

	VkExternalMemoryImageCreateInfo externalInfo = {};
	externalInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
	externalInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

	VkImageDrmFormatModifierExplicitCreateInfoEXT modifierInfo = {};
	modifierInfo.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
	modifierInfo.drmFormatModifier = this->modifier;
	modifierInfo.drmFormatModifierPlaneCount = static_cast<uint32_t>(this->planeCount);
	modifierInfo.pPlaneLayouts = planeLayouts.data();

	if (useModifier) {
		externalInfo.pNext = &modifierInfo;
	}

	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.pNext = &externalInfo;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = vkFormat;
	imageInfo.extent = {.width = this->width, .height = this->height, .depth = 1};
	imageInfo.mipLevels = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = useModifier ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
	imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkImage image = VK_NULL_HANDLE;
	VkResult result = devFuncs->vkCreateImage(device, &imageInfo, nullptr, &image);
	if (result != VK_SUCCESS) {
		qCWarning(logDmabuf) << "Failed to create VkImage for DMA-BUF import, result:" << result;
		return nullptr;
	}

	VkDeviceMemory memory = VK_NULL_HANDLE;

	// dup() is required because vkAllocateMemory with VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
	// takes ownership of the fd on success. Without dup, WlDmaBuffer would double-close.
	const int dupFd =
	    dup(this->planes[0].fd); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
	if (dupFd < 0) {
		qCWarning(logDmabuf) << "Failed to dup() fd for DMA-BUF import";
		goto cleanup_fail; // NOLINT
	}

	{
		VkMemoryRequirements memReqs = {};
		devFuncs->vkGetImageMemoryRequirements(device, image, &memReqs);

		VkMemoryFdPropertiesKHR fdProps = {};
		fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;

		result = getMemoryFdPropertiesKHR(
		    device,
		    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		    dupFd,
		    &fdProps
		);

		if (result != VK_SUCCESS) {
			close(dupFd);
			qCWarning(logDmabuf) << "vkGetMemoryFdPropertiesKHR failed, result:" << result;
			goto cleanup_fail; // NOLINT
		}

		const uint32_t memTypeBits = memReqs.memoryTypeBits & fdProps.memoryTypeBits;

		VkPhysicalDeviceMemoryProperties memProps = {};
		instFuncs->vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);

		uint32_t memTypeIndex = UINT32_MAX;
		for (uint32_t j = 0; j < memProps.memoryTypeCount; ++j) {
			if (memTypeBits & (1u << j)) {
				memTypeIndex = j;
				break;
			}
		}

		if (memTypeIndex == UINT32_MAX) {
			close(dupFd);
			qCWarning(logDmabuf) << "No compatible memory type for DMA-BUF import";
			goto cleanup_fail; // NOLINT
		}

		VkImportMemoryFdInfoKHR importInfo = {};
		importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
		importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
		importInfo.fd = dupFd;

		VkMemoryDedicatedAllocateInfo dedicatedInfo = {};
		dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
		dedicatedInfo.image = image;
		dedicatedInfo.pNext = &importInfo;

		VkMemoryAllocateInfo allocInfo = {};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.pNext = &dedicatedInfo;
		allocInfo.allocationSize = memReqs.size;
		allocInfo.memoryTypeIndex = memTypeIndex;

		result = devFuncs->vkAllocateMemory(device, &allocInfo, nullptr, &memory);
		if (result != VK_SUCCESS) {
			close(dupFd);
			qCWarning(logDmabuf) << "vkAllocateMemory failed, result:" << result;
			goto cleanup_fail; // NOLINT
		}

		result = devFuncs->vkBindImageMemory(device, image, memory, 0);
		if (result != VK_SUCCESS) {
			qCWarning(logDmabuf) << "vkBindImageMemory failed, result:" << result;
			goto cleanup_fail; // NOLINT
		}
	}

	{
		// acquire the DMA-BUF from the foreign (compositor) queue and transition
		// to shader-read layout. oldLayout must be GENERAL (not UNDEFINED) to
		// preserve the DMA-BUF contents written by the external producer. Hopefully.
		window->beginExternalCommands();

		auto* cmdBufPtr = static_cast<VkCommandBuffer*>(
		    ri->getResource(window, QSGRendererInterface::CommandListResource)
		);

		if (cmdBufPtr && *cmdBufPtr) {
			VkCommandBuffer cmdBuf = *cmdBufPtr;

			// find the graphics queue family index for the ownrship transfer.
			uint32_t graphicsQueueFamily = 0;
			uint32_t queueFamilyCount = 0;
			instFuncs->vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &queueFamilyCount, nullptr);
			std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
			instFuncs->vkGetPhysicalDeviceQueueFamilyProperties(
			    physDevice,
			    &queueFamilyCount,
			    queueFamilies.data()
			);
			for (uint32_t i = 0; i < queueFamilyCount; ++i) {
				if (queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
					graphicsQueueFamily = i;
					break;
				}
			}

			VkImageMemoryBarrier barrier = {};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
			barrier.dstQueueFamilyIndex = graphicsQueueFamily;
			barrier.image = image;
			barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			barrier.subresourceRange.baseMipLevel = 0;
			barrier.subresourceRange.levelCount = 1;
			barrier.subresourceRange.baseArrayLayer = 0;
			barrier.subresourceRange.layerCount = 1;
			barrier.srcAccessMask = 0;
			barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

			devFuncs->vkCmdPipelineBarrier(
			    cmdBuf,
			    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			    0,
			    0,
			    nullptr,
			    0,
			    nullptr,
			    1,
			    &barrier
			);
		}

		window->endExternalCommands();

		auto* qsgTexture = QQuickWindowPrivate::get(window)->createTextureFromNativeTexture(
		    reinterpret_cast<quint64>(image),
		    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    static_cast<uint>(vkFormat),
		    QSize(static_cast<int>(this->width), static_cast<int>(this->height)),
		    {}
		);

		// For opaque DRM formats (XRGB, XBGR, etc.), the alpha bytes are underfined.
		// EGL silently forces alpha=1.0 for these, but Vulkan doesn't. Replace Qt's
		// default identity-swizzle VkImageView with one that maps alpha to ONE.
		if (!drmFormatHasAlpha(this->format)) {
			auto* vkTexture = static_cast<QVkTexture*>(qsgTexture->rhiTexture()); // NOLINT

			devFuncs->vkDestroyImageView(device, vkTexture->imageView, nullptr);

			VkImageViewCreateInfo viewInfo = {};
			viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			viewInfo.image = image;
			viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
			viewInfo.format = vkFormat;
			viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
			viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
			viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
			viewInfo.components.a = VK_COMPONENT_SWIZZLE_ONE;
			viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			viewInfo.subresourceRange.levelCount = 1;
			viewInfo.subresourceRange.layerCount = 1;

			result = devFuncs->vkCreateImageView(device, &viewInfo, nullptr, &vkTexture->imageView);
			if (result != VK_SUCCESS) {
				qCWarning(logDmabuf) << "Failed to create alpha-swizzled VkImageView, result:" << result;
			}
		}

		auto* tex = new WlDmaBufferVulkanQSGTexture(devFuncs, device, image, memory, qsgTexture);
		qCDebug(logDmabuf) << "Created WlDmaBufferVulkanQSGTexture" << tex << "from" << this;
		return tex;
	}

cleanup_fail:
	if (image != VK_NULL_HANDLE) {
		devFuncs->vkDestroyImage(device, image, nullptr);
	}
	if (memory != VK_NULL_HANDLE) {
		devFuncs->vkFreeMemory(device, memory, nullptr);
	}
	return nullptr;
}

WlDmaBufferVulkanQSGTexture::~WlDmaBufferVulkanQSGTexture() {
	delete this->qsgTexture;

	if (this->image != VK_NULL_HANDLE) {
		this->devFuncs->vkDestroyImage(this->device, this->image, nullptr);
	}

	if (this->memory != VK_NULL_HANDLE) {
		this->devFuncs->vkFreeMemory(this->device, this->memory, nullptr);
	}

	qCDebug(logDmabuf) << "WlDmaBufferVulkanQSGTexture" << this << "destroyed.";
}

WlDmaBufferQSGTexture::~WlDmaBufferQSGTexture() {
	delete this->qsgTexture;
	this->qsgTexture = nullptr;

	EGLDisplay display = this->eglDisplay;
	if (auto* context = QOpenGLContext::currentContext()) {
		if (display == EGL_NO_DISPLAY) {
			if (auto* eglCtx = context->nativeInterface<QNativeInterface::QEGLContext>()) {
				display = eglCtx->display();
			}
		}
		if (this->glTexture) {
			glDeleteTextures(1, &this->glTexture);
			this->glTexture = 0;
		}
	} else if (this->glTexture) {
		qCWarning(logDmabuf) << "WlDmaBufferQSGTexture destroyed without current GL context; "
		                        "cannot delete GL texture"
		                     << this->glTexture;
	}

	if (this->eglImage != EGL_NO_IMAGE && display != EGL_NO_DISPLAY) {
		eglDestroyImage(display, this->eglImage);
		this->eglImage = EGL_NO_IMAGE;
	}

	qCDebug(logDmabuf) << "WlDmaBufferQSGTexture" << this << "destroyed.";
}

} // namespace qs::wayland::buffer::dmabuf
