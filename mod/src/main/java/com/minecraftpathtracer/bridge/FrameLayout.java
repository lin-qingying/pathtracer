// GENERATED FILE - DO NOT EDIT. Regenerate: python tools/gen_structs.py
// Source: bridge/frame.idl (version 3)
package com.minecraftpathtracer.bridge;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public final class FrameLayout {
  public static final int MAGIC = 0x4D435054;
  public static final int VERSION = 3;
  public static final ByteOrder ORDER = ByteOrder.LITTLE_ENDIAN;

  private FrameLayout() {}

  public static final class Vec3 {
    public static final int SIZE = 12;
    public static final int X = 0;
    public static final int Y = 4;
    public static final int Z = 8;
    private Vec3() {}
  }

  public static final class Mat4 {
    public static final int SIZE = 64;
    public static final int M = 0;
    public static final int M_STRIDE = 4;
    public static final int M_COUNT = 16;
    private Mat4() {}
  }

  public static final class CameraData {
    public static final int SIZE = 148;
    public static final int VIEW = 0;
    public static final int PROJECTION = 64;
    public static final int POSITION = 128;
    public static final int GAME_TIME = 140;
    public static final int WEATHER = 144;
    private CameraData() {}
  }

  public static final class Rect {
    public static final int SIZE = 16;
    public static final int X = 0;
    public static final int Y = 4;
    public static final int WIDTH = 8;
    public static final int HEIGHT = 12;
    private Rect() {}
  }

  public static final class FrameHeader {
    public static final int SIZE = 16;
    public static final int MAGIC = 0;
    public static final int VERSION = 4;
    public static final int FRAME_INDEX = 8;
    public static final int BYTE_SIZE = 12;
    private FrameHeader() {}
  }

  public static final class BlockUpdate {
    public static final int SIZE = 8;
    public static final int LOCAL_INDEX = 0;
    public static final int BLOCK_ID = 4;
    private BlockUpdate() {}
  }

  public static final class SectionDelta {
    public static final int SIZE = 528;
    public static final int SECTION_X = 0;
    public static final int SECTION_Y = 4;
    public static final int SECTION_Z = 8;
    public static final int UPDATE_COUNT = 12;
    public static final int UPDATES = 16;
    public static final int UPDATES_STRIDE = 8;
    public static final int UPDATES_COUNT = 64;
    private SectionDelta() {}
  }

  public static final class SectionFull {
    public static final int SIZE = 4108;
    public static final int SECTION_X = 0;
    public static final int SECTION_Y = 4;
    public static final int SECTION_Z = 8;
    public static final int BLOCKS = 12;
    public static final int BLOCKS_STRIDE = 1;
    public static final int BLOCKS_COUNT = 4096;
    private SectionFull() {}
  }

  public static final class EntityInstance {
    public static final int SIZE = 76;
    public static final int TRANSFORM = 0;
    public static final int MODEL_ID = 64;
    public static final int MATERIAL_ID = 68;
    public static final int FLAGS = 72;
    private EntityInstance() {}
  }

  public static final class ParticleInstance {
    public static final int SIZE = 24;
    public static final int POSITION = 0;
    public static final int LIFE = 12;
    public static final int TEXTURE_ID = 16;
    public static final int COLOR = 20;
    private ParticleInstance() {}
  }

  public static final class MaterialDef {
    public static final int SIZE = 16;
    public static final int ID = 0;
    public static final int ROUGHNESS = 4;
    public static final int METALLIC = 8;
    public static final int FLAGS = 12;
    private MaterialDef() {}
  }

  public static final class FrameData {
    public static final int SIZE = 180;
    public static final int HEADER = 0;
    public static final int CAMERA = 16;
    public static final int VIEWPORT = 164;
    private FrameData() {}
  }

  public static final class ObjectHandle {
    public static final int SIZE = 8;
    public static final int INDEX = 0;
    public static final int GENERATION = 4;
    private ObjectHandle() {}
  }

  public static final class PageHeader {
    public static final int SIZE = 56;
    public static final int MAGIC = 0;
    public static final int VERSION = 4;
    public static final int PAYLOAD_TYPE = 8;
    public static final int RECORD_COUNT = 12;
    public static final int WORLD_EPOCH = 16;
    public static final int RESOURCE_EPOCH = 24;
    public static final int TRANSACTION_ID = 32;
    public static final int PAGE_INDEX = 40;
    public static final int TOTAL_PAGES = 44;
    public static final int OBJECT_REVISION = 48;
    private PageHeader() {}
  }

  public static final class CameraPose {
    public static final int SIZE = 288;
    public static final int VIEW = 0;
    public static final int PROJECTION = 64;
    public static final int INV_VIEW = 128;
    public static final int INV_PROJECTION = 192;
    public static final int POSITION = 256;
    public static final int TAN_HALF_FOV_Y = 268;
    public static final int NEAR_PLANE = 272;
    public static final int FAR_PLANE = 276;
    public static final int JITTER_X = 280;
    public static final int JITTER_Y = 284;
    private CameraPose() {}
  }

  public static final class FirstPersonView {
    public static final int SIZE = 264;
    public static final int VIEW = 0;
    public static final int PROJECTION = 64;
    public static final int PREV_VIEW = 128;
    public static final int PREV_PROJECTION = 192;
    public static final int VISIBLE = 256;
    public static final int FLAGS = 260;
    private FirstPersonView() {}
  }

  public static final class FrameSnapshot {
    public static final int SIZE = 976;
    public static final int HEADER = 0;
    public static final int FRAME_SEQUENCE = 56;
    public static final int CURRENT_CAMERA = 64;
    public static final int PREVIOUS_CAMERA = 352;
    public static final int FIRST_PERSON = 640;
    public static final int SUN_DIRECTION = 904;
    public static final int EXPOSURE = 916;
    public static final int SKY_ZENITH = 920;
    public static final int GAME_TIME = 932;
    public static final int SKY_HORIZON = 936;
    public static final int WEATHER_FLAGS = 948;
    public static final int HISTORY_RESET_FLAGS = 952;
    public static final int RENDER_WIDTH = 956;
    public static final int RENDER_HEIGHT = 960;
    public static final int OUTPUT_WIDTH = 964;
    public static final int OUTPUT_HEIGHT = 968;
    public static final int RESERVED = 972;
    private FrameSnapshot() {}
  }

  public static final class SectionCoord {
    public static final int SIZE = 16;
    public static final int SEC_X = 0;
    public static final int SEC_Y = 4;
    public static final int SEC_Z = 8;
    public static final int FLAGS = 12;
    private SectionCoord() {}
  }

  public static final class SectionFullPage {
    public static final int SIZE = 4176;
    public static final int HEADER = 0;
    public static final int COORD = 56;
    public static final int OFFSET = 72;
    public static final int COUNT = 76;
    public static final int BLOCKSTATE_IDS = 80;
    public static final int BLOCKSTATE_IDS_STRIDE = 4;
    public static final int BLOCKSTATE_IDS_COUNT = 1024;
    private SectionFullPage() {}
  }

  public static final class BlockStateDelta {
    public static final int SIZE = 8;
    public static final int LOCAL_INDEX = 0;
    public static final int BLOCKSTATE_ID = 4;
    private BlockStateDelta() {}
  }

  public static final class SectionDeltaPage {
    public static final int SIZE = 2120;
    public static final int HEADER = 0;
    public static final int COORD = 56;
    public static final int UPDATES = 72;
    public static final int UPDATES_STRIDE = 8;
    public static final int UPDATES_COUNT = 256;
    private SectionDeltaPage() {}
  }

  public static final class SectionUnloadBatch {
    public static final int SIZE = 2104;
    public static final int HEADER = 0;
    public static final int COORDS = 56;
    public static final int COORDS_STRIDE = 16;
    public static final int COORDS_COUNT = 128;
    private SectionUnloadBatch() {}
  }

  public static final class MaterialRecord {
    public static final int SIZE = 64;
    public static final int MATERIAL_ID = 0;
    public static final int ALPHA_MODE = 4;
    public static final int FLAGS = 8;
    public static final int ALBEDO_TEX_ID = 12;
    public static final int ALBEDO_R = 16;
    public static final int ALBEDO_G = 20;
    public static final int ALBEDO_B = 24;
    public static final int ROUGHNESS = 28;
    public static final int EMISSIVE_R = 32;
    public static final int EMISSIVE_G = 36;
    public static final int EMISSIVE_B = 40;
    public static final int METALLIC = 44;
    public static final int ABSORPTION_R = 48;
    public static final int ABSORPTION_G = 52;
    public static final int ABSORPTION_B = 56;
    public static final int IOR = 60;
    private MaterialRecord() {}
  }

  public static final class EntityStateRecord {
    public static final int SIZE = 152;
    public static final int HANDLE = 0;
    public static final int MODEL_ID = 8;
    public static final int MATERIAL_OVERRIDE_ID = 12;
    public static final int CURRENT_TRANSFORM = 16;
    public static final int PREVIOUS_TRANSFORM = 80;
    public static final int VISIBILITY_FLAGS = 144;
    public static final int RESERVED = 148;
    private EntityStateRecord() {}
  }

  public static final class EntityDeleteBatch {
    public static final int SIZE = 1080;
    public static final int HEADER = 0;
    public static final int HANDLES = 56;
    public static final int HANDLES_STRIDE = 8;
    public static final int HANDLES_COUNT = 128;
    private EntityDeleteBatch() {}
  }

  // Little-endian scalar access. Offsets come from the nested classes above.
  public static byte getU8(ByteBuffer b, int off) { return b.order(ORDER).get(off); }
  public static void putU8(ByteBuffer b, int off, byte v) { b.order(ORDER).put(off, v); }
  public static byte getI8(ByteBuffer b, int off) { return b.order(ORDER).get(off); }
  public static void putI8(ByteBuffer b, int off, byte v) { b.order(ORDER).put(off, v); }
  public static short getU16(ByteBuffer b, int off) { return b.order(ORDER).getShort(off); }
  public static void putU16(ByteBuffer b, int off, short v) { b.order(ORDER).putShort(off, v); }
  public static short getI16(ByteBuffer b, int off) { return b.order(ORDER).getShort(off); }
  public static void putI16(ByteBuffer b, int off, short v) { b.order(ORDER).putShort(off, v); }
  public static int getU32(ByteBuffer b, int off) { return b.order(ORDER).getInt(off); }
  public static void putU32(ByteBuffer b, int off, int v) { b.order(ORDER).putInt(off, v); }
  public static int getI32(ByteBuffer b, int off) { return b.order(ORDER).getInt(off); }
  public static void putI32(ByteBuffer b, int off, int v) { b.order(ORDER).putInt(off, v); }
  public static long getU64(ByteBuffer b, int off) { return b.order(ORDER).getLong(off); }
  public static void putU64(ByteBuffer b, int off, long v) { b.order(ORDER).putLong(off, v); }
  public static long getI64(ByteBuffer b, int off) { return b.order(ORDER).getLong(off); }
  public static void putI64(ByteBuffer b, int off, long v) { b.order(ORDER).putLong(off, v); }
  public static float getF32(ByteBuffer b, int off) { return b.order(ORDER).getFloat(off); }
  public static void putF32(ByteBuffer b, int off, float v) { b.order(ORDER).putFloat(off, v); }
  public static double getF64(ByteBuffer b, int off) { return b.order(ORDER).getDouble(off); }
  public static void putF64(ByteBuffer b, int off, double v) { b.order(ORDER).putDouble(off, v); }

  public static boolean validateHeader(ByteBuffer b, int base) {
    return getU32(b, base + FrameHeader.MAGIC) == MAGIC
        && getU32(b, base + FrameHeader.VERSION) == VERSION;
  }
}
