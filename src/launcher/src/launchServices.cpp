#include "launchServices.h"
#include "gameContent.h"
#include <QtCore>
#include <vulkan/vulkan.h>

namespace Launch {
QString Emulator(const QString& root) {
#ifdef Q_OS_WIN
	return root + "/kyty_emulator.exe";
#else
	return root + "/kyty_emulator";
#endif
}

QString Runtime() {
	QDir dir(QCoreApplication::applicationDirPath());
	if (!QFileInfo::exists(Emulator(dir.path()))) dir.cdUp();
	return dir.path();
}

QString Diagnosis(const QString& log) {
	if (log.contains("elf is not valid", Qt::CaseInsensitive))
		return "The executable could not be read. Verify the dump and the selected executable.";
	if (log.contains("device lost", Qt::CaseInsensitive) || log.contains("DeviceLost"))
		return "The Vulkan device stopped responding. Check the graphics driver and retry at native resolution.";
	if (log.contains("Could not find suitable device") || log.contains("Could not load Vulkan"))
		return "Run Smart Launch, check Vulkan support and select an available GPU in Game Settings.";
	if (log.contains("pipeline creation failed", Qt::CaseInsensitive) || log.contains("pipeline.pipeline == nullptr")) {
		QString advice = "The Vulkan driver rejected a shader pipeline. Try another GPU or driver and attach the log with the shader IDs.";
		static const QRegularExpression stages(
		    "pipeline creation failed: result=-?\\d+ ((?:vs=0x[0-9A-Fa-f]+ ps=|cs=)0x[0-9A-Fa-f]+)");
		const auto match = stages.match(log);
		if (match.hasMatch()) advice += "\n" + match.captured(1);
		return advice;
	}
	if (log.contains("SPIR-V", Qt::CaseInsensitive) || log.contains("shader compilation failed", Qt::CaseInsensitive))
		return "Shader compilation failed. Enable shader validation and include the shader log in a compatibility report.";
	if (log.contains("not implemented", Qt::CaseInsensitive))
		return "The game reached an unsupported emulator feature. Include the final function and build from the log in a report.";
	return {};
}

QJsonArray Devices() {
	QJsonArray result;
#ifdef Q_OS_WIN
	QLibrary loader("vulkan-1");
#elif defined(Q_OS_MACOS)
	QLibrary loader("libvulkan.1.dylib");
#else
	QLibrary loader("libvulkan.so.1");
#endif
	const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(loader.resolve("vkGetInstanceProcAddr"));
	if (!get) return result;
	const auto create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "Kyty Smart Launch";
	app.apiVersion = VK_API_VERSION_1_3;
	VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	info.pApplicationInfo = &app;
	VkInstance instance = nullptr;
	if (!create || create(&info, nullptr, &instance) != VK_SUCCESS) return result;
#define LOAD(name) const auto name = reinterpret_cast<PFN_##name>(get(instance, #name))
	LOAD(vkDestroyInstance);
	LOAD(vkEnumeratePhysicalDevices);
	LOAD(vkGetPhysicalDeviceProperties);
	LOAD(vkGetPhysicalDeviceFormatProperties);
	LOAD(vkGetPhysicalDeviceFeatures2);
	LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
	LOAD(vkEnumerateDeviceExtensionProperties);
#undef LOAD
	const auto cleanup = qScopeGuard([&] { if (vkDestroyInstance) vkDestroyInstance(instance, nullptr); });
	if (!vkEnumeratePhysicalDevices || !vkGetPhysicalDeviceProperties || !vkGetPhysicalDeviceFeatures2 ||
	    !vkGetPhysicalDeviceFormatProperties ||
	    !vkGetPhysicalDeviceQueueFamilyProperties || !vkEnumerateDeviceExtensionProperties) return result;
	uint32_t count = 0;
	if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS) return result;
	std::vector<VkPhysicalDevice> devices(count);
	if (vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS) return result;
	for (uint32_t i = 0; i < count; ++i) {
		auto device = devices[i];
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(device, &props);
		QStringList missing, limitations;
		if (props.apiVersion < VK_API_VERSION_1_3) missing << "Vulkan 1.3";
		if (props.limits.maxSamplerAnisotropy < 16.0f) missing << "16x sampler anisotropy";
		// Mirror VulkanFindPhysicalDevice, including its sRGB-to-UNORM storage fallback.
		const auto supports = [&](VkFormat format, VkFormatFeatureFlags flags) {
			VkFormatProperties formats{};
			vkGetPhysicalDeviceFormatProperties(device, format, &formats);
			return (formats.optimalTilingFeatures & flags) == flags;
		};
		constexpr auto texture = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		constexpr auto storage = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		for (auto format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D16_UNORM}) {
			if (!supports(format, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
				missing << QString("depth attachment (VkFormat %1)").arg(int(format));
		}
		for (auto format : {VK_FORMAT_BC3_SRGB_BLOCK, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM}) {
			if (!supports(format, texture)) missing << QString("sampled texture (VkFormat %1)").arg(int(format));
		}
		if (!supports(VK_FORMAT_R8G8B8A8_SRGB, storage) && !supports(VK_FORMAT_R8G8B8A8_UNORM, storage))
			missing << "RGBA8 storage image";
		if (!supports(VK_FORMAT_B8G8R8A8_SRGB, storage) && !supports(VK_FORMAT_B8G8R8A8_UNORM, storage))
			missing << "BGRA8 storage image";
		uint32_t n = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(device, &n, nullptr);
		std::vector<VkQueueFamilyProperties> queues(n);
		vkGetPhysicalDeviceQueueFamilyProperties(device, &n, queues.data());
		if (std::none_of(queues.begin(), queues.end(), [](const auto& q) {
			const auto flags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
			return (q.queueFlags & flags) == flags;
		})) missing << "graphics + compute queue";
		n = 0;
		vkEnumerateDeviceExtensionProperties(device, nullptr, &n, nullptr);
		std::vector<VkExtensionProperties> extensions(n);
		vkEnumerateDeviceExtensionProperties(device, nullptr, &n, extensions.data());
		for (auto ext : {"VK_KHR_swapchain", "VK_EXT_depth_clip_control", "VK_EXT_image_view_min_lod",
		                 "VK_KHR_push_descriptor", "VK_EXT_robustness2", "VK_KHR_maintenance1",
#ifdef Q_OS_MACOS
		                 "VK_KHR_portability_subset"
#else
		                 "VK_EXT_depth_clip_enable"
#endif
		                 }) {
			if (std::none_of(extensions.begin(), extensions.end(), [ext](const auto& e) {
				return strcmp(ext, e.extensionName) == 0;
			})) missing << ext;
		}
		if (props.apiVersion >= VK_API_VERSION_1_3) {
			VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT atomics{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
			VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR, &atomics};
			VkPhysicalDeviceRobustness2FeaturesEXT robust{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &bary};
			VkPhysicalDeviceDepthClipControlFeaturesEXT control{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, &robust};
			VkPhysicalDeviceDepthClipEnableFeaturesEXT clip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, &control};
			VkPhysicalDeviceImageViewMinLodFeaturesEXT lod{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_MIN_LOD_FEATURES_EXT, &clip};
			VkPhysicalDeviceVulkan11Features a{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &lod};
			VkPhysicalDeviceVulkan12Features b{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &a};
			VkPhysicalDeviceVulkan13Features c{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &b};
			VkPhysicalDeviceFeatures2 all{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &c};
			vkGetPhysicalDeviceFeatures2(device, &all);
			if (!bary.fragmentShaderBarycentric) limitations << "fragment barycentrics";
			if (!b.shaderSharedInt64Atomics) limitations << "64-bit shared memory atomics";
			if (!atomics.shaderImageInt64Atomics) limitations << "64-bit image atomics";
			const auto& f = all.features;
#define NEED(group, field) if (!group.field) missing << #field
			NEED(robust, nullDescriptor); NEED(control, depthClipControl); NEED(lod, minLod);
#ifndef Q_OS_MACOS
			NEED(clip, depthClipEnable); NEED(f, depthClamp); NEED(f, depthBounds);
#endif
			NEED(a, storageBuffer16BitAccess); NEED(a, shaderDrawParameters);
			NEED(b, samplerMirrorClampToEdge); NEED(b, storageBuffer8BitAccess);
			NEED(b, timelineSemaphore); NEED(b, shaderOutputLayer); NEED(b, shaderOutputViewportIndex);
			NEED(b, bufferDeviceAddress); NEED(b, shaderBufferInt64Atomics);
			NEED(b, shaderSampledImageArrayNonUniformIndexing); NEED(b, shaderStorageImageArrayNonUniformIndexing);
			NEED(b, shaderStorageBufferArrayNonUniformIndexing); NEED(b, descriptorBindingSampledImageUpdateAfterBind);
			NEED(b, descriptorBindingUpdateUnusedWhilePending); NEED(b, descriptorBindingPartiallyBound);
			NEED(c, robustImageAccess); NEED(c, dynamicRendering); NEED(c, synchronization2);
			NEED(f, sampleRateShading); NEED(f, depthBiasClamp); NEED(f, shaderClipDistance);
			NEED(f, shaderCullDistance); NEED(f, largePoints); NEED(f, multiViewport); NEED(f, fillModeNonSolid);
			NEED(f, fragmentStoresAndAtomics); NEED(f, samplerAnisotropy); NEED(f, robustBufferAccess);
			NEED(f, shaderStorageImageWriteWithoutFormat); NEED(f, shaderImageGatherExtended);
			NEED(f, shaderResourceMinLod); NEED(f, independentBlend); NEED(f, tessellationShader);
			NEED(f, drawIndirectFirstInstance); NEED(f, multiDrawIndirect);
			NEED(f, shaderInt64); NEED(f, vertexPipelineStoresAndAtomics); NEED(f, dualSrcBlend);
#undef NEED
		}
		result.append(QJsonObject{{"index", int(i)}, {"name", QString::fromUtf8(props.deviceName)},
		    {"api", QString("%1.%2.%3").arg(VK_VERSION_MAJOR(props.apiVersion))
		        .arg(VK_VERSION_MINOR(props.apiVersion)).arg(VK_VERSION_PATCH(props.apiVersion))},
		    {"driver", qint64(props.driverVersion)}, {"missing", QJsonArray::fromStringList(missing)},
		    {"limitations", QJsonArray::fromStringList(limitations)}, {"compatible", missing.isEmpty()}});
	}
	return result;
}

QJsonObject Check(const QString& game, int gpu, const QString& executable) {
	QStringList errors, warnings;
	const auto devices = Devices();
	bool supported = false;
	for (const QJsonValue d : devices)
		if ((gpu == -1 || d["index"].toInt() == gpu) && d["compatible"].toBool()) supported = true;
	if (!supported) errors << "No suitable Vulkan 1.3 GPU for this selection. Update the driver or choose Auto in Game Settings.";
	if (!QFileInfo(Emulator(Runtime())).isFile()) errors << "Emulator missing. Restore the emulator executable beside the launcher or in its parent folder.";
	const bool archive = GameContent::IsArchive(game);
	const auto file = executable.isEmpty() || archive ? QString("eboot.bin") : executable;
	if (game.isEmpty() || (!archive && !QFileInfo(game).isDir()) || !GameContent::FileExists(game, file)) {
		errors << "Game unavailable. Reconnect its drive or select a game folder containing " + file + ".";
	} else if (!archive) {
		QFile bin(QDir(game).filePath(file));
		if (!bin.open(QIODevice::ReadOnly)) errors << "Cannot read " + file + ". Check permissions.";
		else {
			const auto magic = bin.read(4);
			// Raw ELF and both SELF signatures accepted by src/loader/elf.cpp.
			if (bin.size() < 64 || (magic != QByteArray::fromHex("7f454c46") &&
			    magic != QByteArray::fromHex("4f153d1d") && magic != QByteArray::fromHex("5414f5ee")))
				errors << "Invalid or truncated " + file + ". Verify the game dump before launching.";
		}
	}
	const auto metadata = QJsonDocument::fromJson(GameContent::ReadFile(game, "sce_sys/param.json", GameContent::MaxMetadataSize)).object();
	auto title = metadata["titleId"].toString();
	// libSaveData reads TITLE_ID only. A content ID can identify a game but
	// must never redirect the automatic backup away from its actual saves.
	const auto saveTitle = title.isEmpty() ? QStringLiteral("UNKNOWN") : title;
	if (title.isEmpty()) {
		warnings << "Missing titleId in sce_sys/param.json. Verify metadata; saves share the UNKNOWN folder.";
		const auto content = metadata["contentId"].toString();
		title = content.size() == 36 && content[6] == '-' && content[16] == '_'
		            ? content.mid(7, 9) : saveTitle;
	}
	if (SavePath(Runtime(), title).isEmpty()) errors << "Invalid title ID. Check sce_sys/param.json.";
	return {{"ok", errors.isEmpty()}, {"title", title}, {"saveTitle", saveTitle}, {"devices", devices},
	        {"errors", QJsonArray::fromStringList(errors)}, {"warnings", QJsonArray::fromStringList(warnings)}};
}
}
