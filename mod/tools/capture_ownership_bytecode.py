"""按 MC 26.3 实际 jar 捕获版本边界证据；只生成 UTF-8 审计产物，不改游戏源码。"""
from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import subprocess
import zipfile


ROOT = Path(__file__).resolve().parents[2]
JAR = ROOT / ".gradle/loom-cache/minecraftMaven/net/minecraft/minecraft-clientOnly-1b0498e74c/26.3/minecraft-clientOnly-1b0498e74c-26.3.jar"
JAVA = Path(os.environ["JAVA_HOME"]) / "bin/javap.exe"
OUTPUT = ROOT / "mod/build/reports/ownership"

CLASSES = [
    "net.minecraft.client.Minecraft",
    "net.minecraft.client.renderer.GameRenderer",
    "net.minecraft.client.renderer.LevelRenderer",
    "net.minecraft.client.renderer.chunk.SectionCompiler",
    "net.minecraft.client.renderer.chunk.SectionRenderDispatcher",
    "net.minecraft.client.renderer.chunk.ChunkSectionsToRender",
    "net.minecraft.client.renderer.chunk.ChunkSectionLayerGroup",
    "net.minecraft.client.renderer.chunk.ChunkSectionLayer",
    "net.minecraft.client.renderer.ViewArea",
    "net.minecraft.client.renderer.entity.EntityRenderDispatcher",
    "net.minecraft.client.renderer.entity.EntityRenderer",
    "net.minecraft.client.renderer.entity.LivingEntityRenderer",
    "net.minecraft.client.renderer.blockentity.BlockEntityRenderDispatcher",
    "net.minecraft.client.renderer.blockentity.BlockEntityRenderer",
    "net.minecraft.client.renderer.SkyRenderer",
    "net.minecraft.client.renderer.CloudRenderer",
    "net.minecraft.client.renderer.WeatherEffectRenderer",
    "net.minecraft.client.renderer.WorldBorderRenderer",
    "net.minecraft.client.renderer.FirstPersonHandsAndItemsRenderer",
    "net.minecraft.client.renderer.ScreenEffectRenderer",
    "net.minecraft.client.renderer.PostChain",
    "net.minecraft.client.renderer.PostPass",
    "net.minecraft.client.renderer.Lightmap",
    "net.minecraft.client.renderer.UiLightmap",
    "net.minecraft.client.renderer.Panorama",
    "net.minecraft.client.renderer.CubeMap",
    "net.minecraft.client.renderer.feature.FeatureRenderDispatcher",
    "net.minecraft.client.renderer.SubmitNodeStorage",
    "net.minecraft.client.renderer.StagedVertexBuffer",
    "net.minecraft.client.particle.ParticleEngine",
    "net.minecraft.client.particle.ParticleGroup",
    "net.minecraft.client.particle.QuadParticleGroup",
    "net.minecraft.client.particle.ElderGuardianParticleGroup",
    "net.minecraft.client.gui.render.GuiRenderer",
    "net.minecraft.client.gui.Gui",
    "net.minecraft.client.gui.Hud",
    "net.minecraft.client.renderer.extract.LevelExtractor",
    "net.minecraft.client.renderer.state.level.ParticlesRenderState",
    "net.minecraft.client.gui.screens.inventory.InventoryScreen",
    "net.minecraft.client.resources.model.ModelManager",
    "net.minecraft.client.renderer.block.BlockStateModelSet",
    "net.minecraft.client.renderer.block.FluidStateModelSet",
    "com.mojang.blaze3d.pipeline.RenderTarget",
    "com.mojang.renderpearl.backend.vulkan.VulkanBackend",
    "com.mojang.renderpearl.backend.vulkan.VulkanDevice",
    "com.mojang.renderpearl.backend.vulkan.VulkanFeatureSets",
    "com.mojang.renderpearl.backend.vulkan.VulkanPhysicalDevice",
    "com.mojang.renderpearl.backend.vulkan.VulkanCommandEncoder",
    "com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface",
    "com.mojang.renderpearl.backend.vulkan.VulkanGpuTexture",
    "com.mojang.renderpearl.backend.vulkan.VulkanQueue$Submission",
    "com.mojang.renderpearl.frontend.FrontendGpuSurface",
]


def capture(name: str) -> dict[str, str]:
    result = subprocess.run([str(JAVA), "-p", "-c", "-s", "-classpath", str(JAR), name],
                            check=True, capture_output=True)
    # 类名和指令由 javap 原样输出；成功输出全部为 UTF-8/ASCII。
    text = result.stdout.decode("utf-8")
    path = OUTPUT / (name + ".javap.txt")
    path.write_text(text, encoding="utf-8", newline="\n")
    return {"class": name, "file": str(path.relative_to(ROOT)),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


def main() -> None:
    with zipfile.ZipFile(JAR) as archive:
        available = {entry[:-6].replace("/", ".") for entry in archive.namelist() if entry.endswith(".class")}
    classes = set(CLASSES)
    classes.update(name for name in available if name.startswith("net.minecraft.client.renderer.chunk.SectionRenderDispatcher$"))
    classes.update(name for name in available if name.startswith("net.minecraft.client.renderer.feature.") and "$" not in name)
    classes.update(name for name in available if name.startswith("net.minecraft.client.gui.render.pip.") and "$" not in name)
    classes.update(name for name in available if name.startswith("net.minecraft.client.renderer.extract.") and "$" not in name)
    missing = classes - available
    if missing:
        raise RuntimeError("实际 MC jar 缺少已登记类：" + ", ".join(sorted(missing)))
    OUTPUT.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
        records = list(executor.map(capture, sorted(classes)))
    manifest = {"minecraft": "26.3", "jar": str(JAR.relative_to(ROOT)),
                "jarSha256": hashlib.sha256(JAR.read_bytes()).hexdigest(),
                "javap": str(JAVA), "arguments": ["-p", "-c", "-s"], "records": records}
    (OUTPUT / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"classes": len(records), "jarSha256": manifest["jarSha256"],
                      "manifest": str(OUTPUT / "manifest.json")}, ensure_ascii=False))


if __name__ == "__main__":
    main()
