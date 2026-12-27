// Independent provider integration with SE native API 1.0.
// Included after InitializeState; no shared runtime DLL or hook chaining.
static lua_State* nativeBoundState;
static bg3api::SEEnterLuaVMProc* nativeEnter;
static bg3api::SEExitLuaVMProc* nativeExit;
static void BindNativeState(lua_State* L){
 if(!L||nativeBoundState==L)return;
 InitializeState(L);nativeBoundState=L;
}
static void NativeStateChanged(bg3api::APIContext context,bg3api::APILuaStateEvent event,lua_State* L,void*){
 if(context!=bg3api::APIContext::Client)return;
 try{
  if(event==bg3api::APILuaStateEvent::Loading)BindNativeState(L);
  else if(event==bg3api::APILuaStateEvent::Unloaded)nativeBoundState=nullptr;
 }catch(std::exception const& e){ReportStartup(std::string("FAILED native lifecycle: ")+e.what());}
}
static void BindExistingNativeState(void*){
 auto L=nativeEnter(bg3api::APIContext::Client);if(!L)return;
 try{BindNativeState(L);}catch(std::exception const& e){ReportStartup(std::string("FAILED native catch-up: ")+e.what());}
 nativeExit(L);
}
static void AttachNativeAPI(HMODULE owner){
 auto version=reinterpret_cast<bg3api::SEGetAPIVersionProc*>(GetProcAddress(owner,"SEGetAPIVersion"));
 auto subscribe=reinterpret_cast<bg3api::SERegisterLuaStateChangeCallbackProc*>(GetProcAddress(owner,"SERegisterLuaStateChangeCallback"));
 auto schedule=reinterpret_cast<bg3api::SEScheduleCallbackOnThreadProc*>(GetProcAddress(owner,"SEScheduleCallbackOnThread"));
 nativeEnter=reinterpret_cast<bg3api::SEEnterLuaVMProc*>(GetProcAddress(owner,"SEEnterLuaVM"));
 nativeExit=reinterpret_cast<bg3api::SEExitLuaVMProc*>(GetProcAddress(owner,"SEExitLuaVM"));
 if(!version||!subscribe||!schedule||!nativeEnter||!nativeExit||!bg3api::IsAPIVersionCompatible(version(),bg3api::APIVersion::VerInitial))
  throw std::runtime_error("SE native API 1.0 is required");
 subscribe(NativeStateChanged,nullptr);
 schedule(bg3api::APIContext::Client,BindExistingNativeState,nullptr);
 Log("SE native API lifecycle registered; no Initialize hook installed");
}
