using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Numerics;

namespace FlareEngine;

internal static unsafe partial class NativeMethods
{
    private const string Library = "EngineNative";
    [StructLayout(LayoutKind.Sequential)]
    internal struct AbiInfo { internal uint Version, TransformSize, PointerSize, Reserved; }
    [StructLayout(LayoutKind.Sequential)]
    internal struct InputState { internal fixed byte Down[256]; internal fixed byte Pressed[256]; internal fixed byte Released[256]; internal int KeyboardConsumed; }
    [StructLayout(LayoutKind.Sequential)]
    internal struct PointerState { internal int X,Y; internal uint Down,Pressed,Released; internal float Wheel; internal int Consumed; }

    [LibraryImport(Library, EntryPoint = "flare_get_abi_info")]
    internal static partial int Abi(out AbiInfo info);
    [LibraryImport(Library, EntryPoint = "flare_get_last_error")]
    internal static partial int LastError(byte* buffer, uint capacity, out uint required);
    [LibraryImport(Library, EntryPoint = "flare_session_create")]
    internal static partial int Create(out ulong handle);
    [LibraryImport(Library, EntryPoint = "flare_session_close")]
    internal static partial int Close(ulong handle);
    [LibraryImport(Library, EntryPoint = "flare_session_set_update")]
    internal static partial int SetUpdate(ulong handle, delegate* unmanaged[Cdecl]<ulong,double,nint,int> callback, nint context);
    [LibraryImport(Library, EntryPoint = "flare_session_set_post_step")]
    internal static partial int SetPostStep(ulong handle, delegate* unmanaged[Cdecl]<ulong,double,nint,int> callback, nint context);
    [LibraryImport(Library, EntryPoint = "flare_session_step")]
    internal static partial int Step(ulong handle, double deltaSeconds);
    [LibraryImport(Library, EntryPoint = "flare_session_get_value")]
    internal static partial int GetValue(ulong handle, out double value);
    [LibraryImport(Library, EntryPoint = "flare_session_set_value")]
    internal static partial int SetValue(ulong handle, double value);
    [LibraryImport(Library, EntryPoint = "flare_session_get_step_count")]
    internal static partial int GetStepCount(ulong handle, out ulong count);
    [LibraryImport(Library, EntryPoint = "flare_session_get_input")]
    internal static partial int GetInput(ulong handle, out InputState input);
    [LibraryImport(Library, EntryPoint = "flare_session_get_pointer")]
    internal static partial int GetPointer(ulong handle, out PointerState input);
    [LibraryImport(Library, EntryPoint = "flare_input_load_actions", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InputLoadActions(ulong handle, string json, uint length);
    [LibraryImport(Library, EntryPoint = "flare_input_action_button", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InputActionButton(ulong handle, string action, uint length, out int down, out int pressed);
    [LibraryImport(Library, EntryPoint = "flare_input_action_axis1d", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InputActionAxis1D(ulong handle, string action, uint length, out float value);
    [LibraryImport(Library, EntryPoint = "flare_input_action_axis2d", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int InputActionAxis2D(ulong handle, string action, uint length, out Vector2 value);
    [LibraryImport(Library, EntryPoint = "flare_input_get_mouse_delta")]
    internal static partial int GetMouseDelta(ulong handle, out Vector2 delta);
    [LibraryImport(Library, EntryPoint = "flare_input_set_cursor_mode")]
    internal static partial int SetCursorMode(ulong handle, int locked, int visible);
    [LibraryImport(Library, EntryPoint = "flare_input_get_cursor_mode")]
    internal static partial int GetCursorMode(ulong handle, out int locked, out int visible);
    [LibraryImport(Library, EntryPoint = "flare_session_run_window", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int RunWindow(ulong handle, string locale, uint length, int visible, ulong maximumFrames);
    [LibraryImport(Library, EntryPoint="flare_session_set_window_capture", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetWindowCapture(ulong handle,string? path,uint length,ulong frame);
    [LibraryImport(Library, EntryPoint="flare_session_set_capture_sequence", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetCaptureSequence(ulong handle,string? path,uint length,ulong count);
    [LibraryImport(Library, EntryPoint="flare_session_set_window_resolution")]
    internal static partial int SetWindowResolution(ulong handle,uint width,uint height);
    [LibraryImport(Library, EntryPoint="flare_session_configure_quality", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int ConfigureQuality(ulong handle,string file,uint length,int showMenu);
    [LibraryImport(Library, EntryPoint="flare_session_set_quality_profiles", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int ConfigureQualityProfiles(ulong handle,string json,uint length);
    [LibraryImport(Library, EntryPoint="flare_session_player_quality")]
    internal static partial int PlayerQuality(ulong handle,int requested,out int current);
    [LibraryImport(Library, EntryPoint="flare_session_set_window_fixed_step")]
    internal static partial int SetWindowFixedStep(ulong handle,double seconds);
    [LibraryImport(Library, EntryPoint="flare_entity_actor_play", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int ActorPlay(ulong handle,ulong stableId,string clip,uint length,float speed,int loop);
    [LibraryImport(Library, EntryPoint="flare_entity_joint_position", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int JointPosition(ulong handle,ulong stableId,string joint,uint length,out Vector3 position,out int found);
    [LibraryImport(Library, EntryPoint="flare_entity_set_camera_fov")]
    internal static partial int SetCameraFov(ulong handle,ulong stableId,float fov);
    [LibraryImport(Library, EntryPoint="flare_session_set_look")]
    internal static partial int SetLook(ulong handle,float mode,float blend);
    [LibraryImport(Library, EntryPoint="flare_session_set_dof")]
    internal static partial int SetDof(ulong handle,float focusDistance,float focusRange,float blur);
    [LibraryImport(Library, EntryPoint="flare_session_set_ray_tracing")]
    internal static partial int SetRayTracing(ulong handle,int enabledOverride,int denoiserOverride);
    [LibraryImport(Library, EntryPoint="flare_session_set_temporal_upscaling")]
    internal static partial int SetTemporalUpscaling(ulong handle,int enabledOverride,float renderScale);
    [LibraryImport(Library, EntryPoint="flare_entity_set_mesh", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetMesh(ulong handle,ulong entity,string asset,uint length,int castsShadow,int receivesShadow);
    [LibraryImport(Library, EntryPoint="flare_camera_project_direction")]
    internal static partial int ProjectDirection(ulong handle,ulong cameraStableId,Vector3 direction,out Vector2 screenUv,out int inFront);
    [LibraryImport(Library, EntryPoint="flare_camera_screen_point_to_ray")]
    internal static partial int ScreenPointToRay(ulong handle,ulong cameraStableId,Vector2 screenPixel,out Vector3 origin,out Vector3 direction);
    [LibraryImport(Library, EntryPoint="flare_session_set_sky", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetSky(ulong handle,string? json,uint length);
    [LibraryImport(Library, EntryPoint = "flare_session_request_stop")]
    internal static partial int RequestStop(ulong handle);
    [LibraryImport(Library, EntryPoint="flare_session_set_locale", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetLocale(ulong session,string locale,uint length);
    [LibraryImport(Library, EntryPoint="flare_session_text", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int Text(ulong session,string key,uint length,byte* buffer,uint capacity,out uint required);
    [LibraryImport(Library, EntryPoint="flare_session_set_asset_root", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int SetAssetRoot(ulong session,string root,uint rootLength,string cache,uint cacheLength);
    [LibraryImport(Library, EntryPoint="flare_assets_list")]
    internal static partial int AssetList(ulong session,byte* output,uint capacity,out uint required);
    [LibraryImport(Library, EntryPoint="flare_assets_load_model_info", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int LoadModelInfo(ulong session,string id,uint length,out ModelInfo info);
    [LibraryImport(Library, EntryPoint="flare_session_set_editor_callback")]
    internal static partial int SetEditorCallback(ulong session,delegate* unmanaged[Cdecl]<ulong,int,nint,int> callback,nint context);
    [LibraryImport(Library, EntryPoint="flare_session_run_editor", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int RunEditor(ulong session,string root,uint rootLength,string locale,uint localeLength,int visible,ulong maximumFrames,int startPlaying);
    [LibraryImport(Library, EntryPoint="flare_editor_set_playing")]
    internal static partial int EditorSetPlaying(ulong session,int playing);
    [LibraryImport(Library, EntryPoint="flare_session_set_editor_data")]
    internal static partial int SetEditorData(ulong session,delegate* unmanaged[Cdecl]<ulong,ulong,byte*,uint,byte*,uint,uint*,nint,int> callback,nint context);
    [LibraryImport(Library, EntryPoint="flare_editor_inspector_query")]
    internal static partial int InspectorQuery(ulong session,ulong entity,byte* output,uint capacity,out uint required);
    [LibraryImport(Library, EntryPoint="flare_editor_inspector_apply", StringMarshalling=StringMarshalling.Utf8)]
    internal static partial int InspectorApply(ulong session,ulong entity,string request,uint length);
    [LibraryImport(Library, EntryPoint = "flare_entity_create", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int CreateEntity(ulong handle, string name, uint length, out ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_entity_destroy")]
    internal static partial int DestroyEntity(ulong handle, ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_entity_is_alive")]
    internal static partial int IsAlive(ulong handle, ulong entity, out int alive);
    [LibraryImport(Library,EntryPoint="flare_entity_get_enabled")]
    internal static partial int GetEntityEnabled(ulong session,ulong entity,out int enabled);
    [LibraryImport(Library,EntryPoint="flare_entity_set_enabled")]
    internal static partial int SetEntityEnabled(ulong session,ulong entity,int enabled);
    [LibraryImport(Library,EntryPoint="flare_script_component_attach")]
    internal static partial int ScriptComponentAttach(ulong session,ulong owner,ulong controlled,int enabled,out ulong component);
    [LibraryImport(Library,EntryPoint="flare_script_component_remove")]
    internal static partial int ScriptComponentRemove(ulong session,ulong component);
    [LibraryImport(Library,EntryPoint="flare_script_component_set_enabled")]
    internal static partial int ScriptComponentEnabled(ulong session,ulong component,int enabled);
    [LibraryImport(Library,EntryPoint="flare_script_component_state")]
    internal static partial int ScriptComponentState(ulong session,ulong component,out int alive,out int active);
    [LibraryImport(Library,EntryPoint="flare_script_component_count")]
    internal static partial int ScriptComponentCount(ulong session,out uint count);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_transform")]
    internal static partial int GetTransform(ulong handle, ulong entity, out Transform transform);
    [LibraryImport(Library, EntryPoint = "flare_entity_set_transform")]
    internal static partial int SetTransform(ulong handle, ulong entity, in Transform transform);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_world_transform")]
    internal static partial int GetWorldTransform(ulong handle, ulong entity, out Transform transform);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_parent")]
    internal static partial int GetParent(ulong handle, ulong entity, out ulong parent);
    [LibraryImport(Library, EntryPoint = "flare_entity_set_parent")]
    internal static partial int SetParent(ulong handle, ulong entity, ulong parent, int keepWorld);
    [LibraryImport(Library, EntryPoint = "flare_entity_duplicate")]
    internal static partial int DuplicateEntity(ulong handle, ulong source, Vector3* overridePos, float* overrideRotXyzw, ulong* outSourceStableIds, ulong* outClonedEntities, uint capacity, out uint outCount);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_stable_id")]
    internal static partial int GetStableId(ulong handle, ulong entity, out ulong id);
    [LibraryImport(Library, EntryPoint = "flare_entity_find")]
    internal static partial int FindEntity(ulong handle, ulong id, out ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_entity_find_by_name", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int FindEntityByName(ulong handle, string name, uint length, out ulong entity, out int found);
    [LibraryImport(Library, EntryPoint = "flare_entity_find_by_tag", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int FindEntityByTag(ulong handle, string tag, uint length, out ulong entity, out int found);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_name")]
    internal static partial int GetName(ulong handle, ulong entity, byte* buffer, uint capacity, out uint required);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_tag")]
    internal static partial int GetTag(ulong handle, ulong entity, byte* buffer, uint capacity, out uint required);
    [LibraryImport(Library, EntryPoint = "flare_entity_set_tag", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int SetTag(ulong handle, ulong entity, string tag, uint length);
    [LibraryImport(Library, EntryPoint = "flare_entity_get_layer")]
    internal static partial int GetLayer(ulong handle, ulong entity, out uint layer);
    [LibraryImport(Library, EntryPoint = "flare_entity_set_layer")]
    internal static partial int SetLayer(ulong handle, ulong entity, uint layer);
    [LibraryImport(Library, EntryPoint = "flare_scene_export")]
    internal static partial int ExportScene(ulong handle, byte* buffer, uint capacity, out uint required);
    [LibraryImport(Library, EntryPoint = "flare_scene_import", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ImportScene(ulong handle, string json, uint length);
    [LibraryImport(Library, EntryPoint = "flare_audio_play", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int AudioPlay(ulong session, string assetId, uint length, in AudioPlayDescription description, out ulong voice);
    [LibraryImport(Library, EntryPoint = "flare_audio_stop_voice")]
    internal static partial int AudioStopVoice(ulong session, ulong voice);
    [LibraryImport(Library, EntryPoint = "flare_audio_is_voice_playing")]
    internal static partial int AudioIsVoicePlaying(ulong session, ulong voice, out int playing);
    [LibraryImport(Library, EntryPoint = "flare_audio_set_voice_parameters")]
    internal static partial int AudioSetVoiceParameters(ulong session, ulong voice, in AudioPlayDescription description);
    [LibraryImport(Library, EntryPoint = "flare_audio_play_source")]
    internal static partial int AudioPlaySource(ulong session, ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_audio_stop_source")]
    internal static partial int AudioStopSource(ulong session, ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_audio_is_source_playing")]
    internal static partial int AudioIsSourcePlaying(ulong session, ulong entity, out int playing);
    [LibraryImport(Library, EntryPoint = "flare_audio_set_master_volume")]
    internal static partial int AudioSetMasterVolume(ulong session, float volume);
    [LibraryImport(Library, EntryPoint = "flare_audio_get_master_volume")]
    internal static partial int AudioGetMasterVolume(ulong session, out float volume);
    [LibraryImport(Library, EntryPoint = "flare_audio_set_paused")]
    internal static partial int AudioSetPaused(ulong session, int paused);
    [LibraryImport(Library, EntryPoint = "flare_audio_stop_all")]
    internal static partial int AudioStopAll(ulong session);
    [LibraryImport(Library, EntryPoint = "flare_audio_active_voice_count")]
    internal static partial int AudioActiveVoiceCount(ulong session, out uint count);
    [LibraryImport(Library, EntryPoint = "flare_audio_use_null_backend")]
    internal static partial int AudioUseNullBackend(ulong session, int forceNull);
    [LibraryImport(Library, EntryPoint = "flare_particles_emit_burst")]
    internal static partial int ParticlesEmitBurst(ulong session, ulong entity, uint count, out uint spawned);
    [LibraryImport(Library, EntryPoint = "flare_particles_set_playing")]
    internal static partial int ParticlesSetPlaying(ulong session, ulong entity, int playing);
    [LibraryImport(Library, EntryPoint = "flare_particles_clear")]
    internal static partial int ParticlesClear(ulong session, ulong entity);
    [LibraryImport(Library, EntryPoint = "flare_particles_active_count")]
    internal static partial int ParticlesActiveCount(ulong session, ulong entity, out uint count);
    [LibraryImport(Library, EntryPoint = "flare_particles_emitter_count")]
    internal static partial int ParticlesEmitterCount(ulong session, out uint count);

    [StructLayout(LayoutKind.Sequential)]
    internal struct NavPathInfo
    {
        internal int Status;
        internal uint WaypointCount;
        internal float TotalLengthMeters;
    }

    [LibraryImport(Library, EntryPoint = "flare_nav_find_path", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int NavFindPath(
        ulong session,
        string navAssetId,
        uint navAssetLength,
        Vector3 start,
        Vector3 goal,
        Vector3* outWaypoints,
        uint maxWaypoints,
        out NavPathInfo info);

    [LibraryImport(Library, EntryPoint = "flare_nav_set_destination")]
    internal static partial int NavSetDestination(ulong session, ulong entity, Vector3 target);

    [LibraryImport(Library, EntryPoint = "flare_nav_stop_agent")]
    internal static partial int NavStopAgent(ulong session, ulong entity);

    [LibraryImport(Library, EntryPoint = "flare_nav_remaining_distance")]
    internal static partial int NavRemainingDistance(ulong session, ulong entity, out float meters);

    [LibraryImport(Library, EntryPoint = "flare_nav_agent_status")]
    internal static partial int NavAgentStatus(ulong session, ulong entity, out int status);
}

internal sealed class NativeSessionHandle : SafeHandle
{
    internal GCHandle CallbackContext;
    internal NativeSessionHandle(ulong value) : base(nint.Zero, true) => SetHandle(unchecked((nint)value));
    public override bool IsInvalid => handle == nint.Zero;
    protected override bool ReleaseHandle()
    {
        // 原生 close 先解除回调，再释放弱句柄；允许终结器线程关闭已空闲的 session。
        var result = NativeMethods.Close(unchecked((ulong)handle));
        if (result != 0 && result != 2) return false;
        if (CallbackContext.IsAllocated) CallbackContext.Free();
        return true;
    }
}
