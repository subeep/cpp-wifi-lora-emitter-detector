// Exercises production navigation with real mouse/keyboard events, disconnected.
#include "gui/app_shell.hpp"
#include "gui/rf_workspace.hpp"
#include "ml_panel.hpp"
#include "device_inventory_panel.hpp"
#include "imgui_internal.h"
#include "backends/imgui_impl_opengl3.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>
using namespace rfmon::gui;
static void require(bool value,const char* why){if(!value)throw std::runtime_error(why);}
int main(int argc,char** argv) {
    auto display=eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,EGL_DEFAULT_DISPLAY,nullptr);
    require(eglInitialize(display,nullptr,nullptr)&&eglBindAPI(EGL_OPENGL_API),"Offscreen EGL unavailable");
    EGLint attrs[]={EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_BIT,EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_NONE};
    EGLConfig config;EGLint count;require(eglChooseConfig(display,attrs,&config,1,&count)&&count,"EGL config");
    EGLint dims[]={EGL_WIDTH,1600,EGL_HEIGHT,1000,EGL_NONE};
    auto surface=eglCreatePbufferSurface(display,config,dims);auto context=eglCreateContext(display,config,EGL_NO_CONTEXT,nullptr);
    require(eglMakeCurrent(display,surface,surface,context),"EGL make current");
    ImGui::CreateContext();auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.DisplaySize={1600,1000};io.DeltaTime=1.f/60;
    configure_font();apply_theme();ImGui_ImplOpenGL3_Init("#version 130");
    rfmon::ml::Inference inference;
    State state;Context ctx;ctx.radio="USRP X310";ctx.band="Wi-Fi 2.4 GHz";ctx.run="synthetic-display";
    rf::State rf_state;
    const int64_t now=1793800000;
    int64_t ui_now=now;
    rfmon::WifiPacketRow beacon;
    beacon.freq_mhz=2437; beacon.enrolment_source="fixture-beacon"; beacon.host_time_ns=(now-1)*1000000000;
    beacon.frame_type="Mgmt/Beacon"; beacon.master_key="02:00:00:00:00:01";
    rfmon::LoraPacketRow uplink;
    uplink.freq_mhz=865.402; uplink.capture_seq=3; uplink.host_time_ns=(now-4)*1000000000; uplink.status="Decoded";
    rfmon::shortrange::Snapshot short_range;
    short_range.recent_ble.emplace_back();
    short_range.recent_ble.front().channel=38;
    short_range.recent_ble.front().host_ns=(now-3)*1000000000;
    short_range.recent_ble.front().summary="Advertisement";
    short_range.recent_zigbee.emplace_back();
    short_range.recent_zigbee.front().channel=15;
    short_range.recent_zigbee.front().host_ns=(now-2)*1000000000;
    short_range.recent_zigbee.front().summary="Data frame";
    rfmon::WifiPacketRow burst;
    burst.freq_mhz=2443; burst.enrolment_source="fixture-burst"; burst.host_time_ns=(now-5)*1000000000;
    burst.modulation="OFDM";
    const auto observations=rf::observations({beacon,burst},{uplink},short_range);
    require(observations.size()==5 && observations[0].mhz==2437 && observations[1].mhz==2425 &&
            observations[2].mhz==2426 && observations[3].mhz==865.402 && observations[4].mhz==2443,
            "Observation center positions or ordering changed");
    rfmon::wifi_security::SecuritySnapshot wifi_security;
    rfmon::lora_rules::Snapshot lora_incidents;
    rfmon::lora_security::Snapshot lora_coverage;
    rfmon::CoordinatedStatus coordinated;
    rfmon::ScannerStatus receiver;
    const rf::Actions rf_actions{[](rf::Tool,const std::string&,uint64_t){},{},{},
        [&](Page page){state.page=page;}};
    const std::string scan_mode=rfmon::BAND_COORDINATED;
    receiver.connected=true;
    receiver.active_band=rfmon::BAND_WIFI_5G;
    for (const auto* band : {rfmon::BAND_SUB_GHZ, rfmon::BAND_WIFI_2G4, rfmon::BAND_WIFI_5G}) {
        auto& slot=coordinated.slots.emplace_back();
        slot.band=band;
        slot.enabled=true;
    }
    int commands=0;bool preview=false,stft_mode=false;ImVec2 command_center,rf_tabs;std::string text;
    ImGuiID band_table_id=0;
    rfmon::ml::Result stft_result;auto stft=std::make_shared<rfmon::ml::StftPreview>();
    stft->db_min=-100;stft->db_max=20;stft->pixels.resize(256*625);
    for(int f=0;f<256;++f)for(int t=0;t<625;++t)
        stft->pixels[f*625+t]=(std::abs(f-(90+t/5))<3|| (t>450&&t<500&&f>30&&f<210))?235:20;
    stft_result.stft=stft;stft_result.center=2440e6;stft_result.capture=42;stft_result.current=true;
    stft_result.completed=std::chrono::steady_clock::now();
    // Synthetic device rows (no receiver): one or two per technology.
    std::vector<rfmon::devices::Device> devices;
    rfmon::devices::PanelState devices_panel;
    {
        using rfmon::devices::Technology;
        auto add=[&](Technology t,const char* id,const char* kind,const char* name,const char* role,const char* vendor,const char* ch,uint64_t n,int64_t age,double hz){
            rfmon::devices::Device d;d.technology=t;d.identifier=id;d.key=std::string(rfmon::devices::technology_name(t))+" "+id;d.identifier_kind=kind;
            d.name=name;d.role=role;d.vendor=vendor;d.channel=ch;d.observations=n;d.observations_unit="frames";d.first_seen=now-age-600;d.last_seen=now-age;
            d.last_reception=rfmon::devices::Device::Reception{hz,d.last_seen};
            d.details.push_back({"Note","SYNTHETIC fixture row"});devices.push_back(d);};
        add(Technology::Wifi24,"02:00:00:00:00:01","MAC (global)","SYNTHETIC-AP","AP / network interface","Example Vendor","ch 6",420,3,2437e6);
        add(Technology::Wifi24,"02:00:00:00:00:02","MAC (locally administered / randomised)","","Station transmitter (observed)","","ch 6",37,60,2437e6);
        add(Technology::Wifi5,"02:00:00:00:00:03","MAC (global)","SYNTHETIC-5G","AP / network interface","Example Vendor","ch 36",900,1,5180e6);
        add(Technology::Bluetooth,"C0:FF:EE:00:00:01","random static","SYNTHETIC-TAG","Advertiser","","BLE 37, 38, 39",1200,0,2426e6);
        add(Technology::Zigbee,"PAN 0x1A62 / 0x0000","PAN + short address","","Coordinator","","ch 15",55,90,2425e6);
        add(Technology::Lora,"26011BDA","DevAddr","SYNTHETIC-LORA","End device (uplink seen)","","865.402 MHz SF7",9,4,865.402e6);
        devices[0].power_db=-42;
        devices[1].power_db=-67;
        devices[3].power_db=-51;
        devices[4].power_db=-55;
        devices[5].power_db=-73;
        devices_panel.selected=devices[0].key;
    }
    auto frame=[&](bool log=false){
        ImGui_ImplOpenGL3_NewFrame();ImGui::NewFrame();if(log)ImGui::LogToBuffer(0);
        draw_workspace(state,ctx,true,[&](Page page){
            ImGui::TextUnformatted("SYNTHETIC UI fixture — receiver disconnected; no RF acquisition");
            if(!preview) {
            if(ImGui::Button("Explicit fixture command"))++commands;
            auto a=ImGui::GetItemRectMin(),b=ImGui::GetItemRectMax();command_center={(a.x+b.x)/2,(a.y+b.y)/2};
            if(section("Complete retained details",true))ImGui::TextUnformatted("Unavailable values remain unavailable; exact raw evidence retained.");
            }
            if(page==Page::Settings)draw_capabilities(true,true);
            if(page==Page::RfMonitor || page==Page::RfCoverage) {
                const rf::Inputs inputs{devices,observations,wifi_security,lora_incidents,lora_coverage,
                    short_range,coordinated,receiver,scan_mode,10,ui_now};
                if (page==Page::RfCoverage) rf::draw_coverage(rf_state,inputs,rf_actions);
                else {
                    rf_tabs=ImGui::GetCursorScreenPos();
                    band_table_id=ImGui::GetID("RF activity bands");
                    rf::draw(rf_state,inputs,rf_actions);
                }
            }
            if(page==Page::ModelInference) {
                if(stft_mode)rfmon::ml::draw_stft_preview(stft_result);
                else rfmon::ml::draw_panel(inference,false,"wifi_2g4");
            }
            if(page==Page::Overview){Overview data;data.captures=12;data.groups=4;draw_overview(state,ctx,data,true,[]{note("Synthetic fixture: frequency map unavailable; no RF samples acquired.");},
                [&]{rfmon::devices::draw_panel(devices_panel,devices,now);});}
        });
        if(log){text=ImGui::GetCurrentContext()->LogBuffer.c_str();ImGui::LogFinish();}
        ImGui::Render();require(ImGui::GetCurrentContext()->ErrorCountCurrentFrame==0,"ImGui state error");require(ImGui::GetDrawData()->TotalVtxCount>0,"Empty draw data");
        glViewport(0,0,int(io.DisplaySize.x),int(io.DisplaySize.y));glClearColor(.065,.085,.115,1);glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());require(glGetError()==GL_NO_ERROR,"OpenGL error");
    };
    auto click=[&](ImVec2 pos){io.AddMousePosEvent(pos.x,pos.y);frame();io.AddMouseButtonEvent(0,true);frame();io.AddMouseButtonEvent(0,false);frame();};
    frame();frame();
    const auto& style=ImGui::GetStyle();
    ImGuiWindow* sidebar=nullptr;
    for (auto* window : ImGui::GetCurrentContext()->Windows)
        if (std::string(window->Name).find("/Workspace navigation_")!=std::string::npos) sidebar=window;
    require(sidebar,"Workspace sidebar missing");
    const auto first_row=sidebar->DC.CursorStartPos;
    const float row_height=ImGui::GetFrameHeight();
    const auto click_sidebar=[&](int row){
        click({first_row.x+ImGui::GetFontSize(),first_row.y+row_height/2+row*(row_height+style.ItemSpacing.y)});
    };
    frame(true);
    require(text.find("Captures")==std::string::npos,"Captures still appears in the workspace sidebar");
    for (const auto* label : {"Wi-Fi enrolment", "Bluetooth & Zigbee tools", "LoRaWAN devices", "LoRa RF emitters"})
        require(text.find(label)==std::string::npos,"Devices still shows a protocol shortcut below the bands");
    rf_state.view=rf::View::Activity;
    rf_state.selected=observations[1];
    click_sidebar(1);require(state.page==Page::Drones,"Drones workspace did not open");
    click_sidebar(2);require(state.page==Page::Settings,"Settings workspace did not open");
    click_sidebar(0);
    require(state.page==Page::RfMonitor && commands==0,"Workspace navigation changed receiver state");
    require(rf_state.view==rf::View::Activity && rf_state.selected && rf_state.selected->key==observations[1].key,
            "Sidebar navigation discarded the selected activity");
    require(!inference.snapshot().enabled,"Navigation started inference");
    float advanced_x=rf_tabs.x;
    for (const auto* label : {"Devices", "Activity", "Incidents (0)"})
        advanced_x+=ImGui::CalcTextSize(label).x+2*style.FramePadding.x+style.ItemSpacing.x;
    advanced_x+=ImGui::CalcTextSize("Advanced tools").x/2+style.FramePadding.x;
    click({advanced_x,rf_tabs.y+row_height/2});
    auto& popups=ImGui::GetCurrentContext()->OpenPopupStack;
    require(!popups.empty() && popups.back().Window,"Advanced tools did not open");
    frame(true);
    require(text.find("Coverage")!=std::string::npos && text.find("Overview")==std::string::npos,
            "Advanced tools menu contains the wrong destinations");
    const auto first_tool=popups.back().Window->DC.CursorStartPos;
    click({first_tool.x+ImGui::GetFontSize(),first_tool.y+ImGui::GetTextLineHeight()/2});
    require(state.page==Page::RfCoverage && commands==0,"Advanced tools did not open Coverage");
    const ImVec2 home{sidebar->Pos.x+sidebar->Size.x+style.ItemSpacing.x+style.FramePadding.x+
        ImGui::CalcTextSize("Home").x/2,sidebar->Pos.y+row_height/2};
    click(home);
    require(state.page==Page::RfMonitor && rf_state.view==rf::View::Activity && rf_state.selected &&
            rf_state.selected->key==observations[1].key && commands==0,
            "Home did not return to the selected RF activity");
    state.page=Page::Wifi24;
    frame();
    click(home);
    require(state.page==Page::RfMonitor && commands==0,"Wi-Fi tools did not offer Home");
    frame(true);
    require(text.find("Advanced tools")!=std::string::npos && text.find("Coverage")==std::string::npos &&
            text.find("Receiver setup")==std::string::npos,"RF Monitor tabs contain a duplicate destination");
    auto band_text=text.substr(0,text.find("Follow live"));
    require(band_text.find("Band activity")!=std::string::npos && band_text.find("2437 (2)")!=std::string::npos &&
            band_text.find("2426")!=std::string::npos && band_text.find("3 devices")!=std::string::npos &&
            band_text.find("dBFS")==std::string::npos &&
            text.find("Selected activity")!=std::string::npos,"Recent device markers or packet inspector missing");
    for (const auto& device : devices) {
        require((device.name.empty() || band_text.find(device.name)==std::string::npos) &&
                band_text.find(device.identifier)==std::string::npos,"The bands exposed a device name or identifier");
    }
    require(band_text.find("2425")==std::string::npos && band_text.find("2443")==std::string::npos &&
            text.find("OFDM burst")!=std::string::npos,"Packet-only activity leaked onto the band");
    rf_state.follow=false;
    rf_state.paused=observations;
    ++ui_now;
    frame(true);
    band_text=text.substr(0,text.find("Follow live"));
    require(band_text.find("2 devices")!=std::string::npos && band_text.find("2437 (2)")==std::string::npos &&
            band_text.find("2437")!=std::string::npos,
            "A device older than 60 seconds stayed marked with Activity paused");
    require(text.find("In scan plan")!=std::string::npos && text.find("Outside scan plan")==std::string::npos,
            "A coordinated receive visit was mistaken for the selected scan mode");
    const auto* band_table=ImGui::TableFindByID(band_table_id);
    require(band_table && band_table->ColumnsCount==4,"Band layout not found");
    const auto& sub_ghz=band_table->Columns[0];
    const float marker_x=sub_ghz.WorkMinX+(sub_ghz.WorkMaxX-sub_ghz.WorkMinX)*(865.402f-863.f)/5.f;
    const float title_y=band_table->RowPosY1+style.CellPadding.y;
    const float marker_y=title_y+ImGui::GetTextLineHeightWithSpacing()+2*row_height+8+row_height/2;
    io.AddMousePosEvent(marker_x,marker_y);
    for (int i=0; i<36; ++i) frame();
    frame(true);
    require(text.find("SYNTHETIC-LORA")!=std::string::npos,"Single marker hover omitted the device name");
    io.AddMouseButtonEvent(0,true);frame();
    devices.back().power_db=-74;  // Power refresh must preserve the marker's click target.
    io.AddMouseButtonEvent(0,false);frame();
    frame(true);
    require(rf_state.view==rf::View::Devices && rf_state.devices.selected==devices.back().key &&
            text.find("Selected device")!=std::string::npos && text.find("865.402000 MHz")!=std::string::npos &&
            text.find("SYNTHETIC-LORA",text.find("Selected device"))!=std::string::npos,
            "Clicking a band marker did not show the device inspector");
    const auto last_seen_header=text.find("Last seen");
    const auto rssi_header=text.find("RSSI (dBFS)");
    require(last_seen_header!=std::string::npos && rssi_header>last_seen_header &&
            rssi_header<text.find("Selected device") && text.find("-74.0",rssi_header)<text.find("Selected device"),
            "The device list did not show RSSI beside Last seen");
    click(command_center);require(commands==1,"Explicit action must issue exactly one command");
    rf_state.view=rf::View::Activity;
    ui_now=now;
    const auto device_count=devices.size();
    auto cochannel=devices[1];
    cochannel.power_db=-83;
    for (const auto* id : {"02:00:00:00:00:04", "02:00:00:00:00:05"}) {
        cochannel.identifier=id;
        cochannel.key="Wi-Fi 2.4 GHz " + cochannel.identifier;
        --*cochannel.power_db;
        devices.push_back(cochannel);
    }
    devices[3].last_reception->center_hz=2437e6;
    frame(true);
    band_text=text.substr(0,text.find("Follow live"));
    require(band_text.find("5 devices")!=std::string::npos && band_text.find("2437 (4)")!=std::string::npos &&
            band_text.find("2437 (5)")==std::string::npos,"Same-frequency Wi-Fi and Bluetooth shared a count");
    band_table=ImGui::TableFindByID(band_table_id);
    const auto& band_24=band_table->Columns[1];
    const float group_x=band_24.WorkMinX+(band_24.WorkMaxX-band_24.WorkMinX)*(2437.f-2400.f)/83.5f;
    io.AddMousePosEvent(group_x,marker_y);
    for (int i=0; i<36; ++i) frame();
    frame(true);
    require(text.find("SYNTHETIC-AP")!=std::string::npos && text.find(cochannel.identifier)!=std::string::npos &&
            text.find("SYNTHETIC-TAG")==std::string::npos,"Group hover did not show only its members' names or IDs");
    click({group_x,marker_y});
    frame(true);
    require(text.find(cochannel.identifier+"  2437 MHz  60s ago")!=std::string::npos &&
            text.find("SYNTHETIC-TAG")==std::string::npos &&
            !popups.empty() && popups.back().Window && !popups.back().Window->DC.ChildWindows.empty(),
            "Grouped marker must list only members of its frequency and protocol");
    const auto list_start=popups.back().Window->DC.ChildWindows[0]->DC.CursorStartPos;
    click({list_start.x+50,list_start.y+3*ImGui::GetTextLineHeightWithSpacing()+ImGui::GetTextLineHeight()/2});
    require(rf_state.view==rf::View::Devices && rf_state.devices.selected==cochannel.key,
            "Selecting a co-channel device from the band list did not open its details");
    devices.resize(device_count);
    devices[3].last_reception->center_hz=2426e6;
    rf_state.devices.selected=devices.back().key;
    ctx.stalled=true;ctx.overflow=true;ctx.error="Synthetic recording failure";frame(true);
    require(text.find("RX stalled")!=std::string::npos&&text.find("Synthetic recording failure")!=std::string::npos,"Material warnings hidden");
    require(commands==1&&ctx.band=="Wi-Fi 2.4 GHz","Passive rendering changed acquisition");
    state.page=Page::Overview;frame();frame(true);
    require(text.find("SYNTHETIC-AP")!=std::string::npos&&text.find("26011BDA")!=std::string::npos&&text.find("6 of 6 identifiers shown")!=std::string::npos,"Combined device list missing");
    std::snprintf(devices_panel.search,sizeof devices_panel.search,"%s","zigbee");frame();frame(true);
    require(text.find("1 of 6 identifiers shown")!=std::string::npos,"Device search did not filter");
    devices_panel.search[0]=0;
    for(float scale:{1.f,1.25f,1.5f,2.f}) {
        state.scale=scale;apply_theme(scale,true);io.DisplaySize={1280,800};frame();frame();
        state.legacy=true;frame();state.legacy=false;
        require(commands==1,"Scale/layout switch emitted command");
    }
    io.DisplaySize={560,440};state.page=Page::RfMonitor;frame();frame();
    require(commands==1,"Compact navigation emitted a receiver command");
    io.DisplaySize={1280,800};
    preview=true;ctx.error.clear();ctx.stalled=false;ctx.overflow=false;
    state.page=Page::ModelInference;frame(true);
    require(text.find("DSP triage (observation only)")!=std::string::npos,"DSP observation control missing");
    require(text.find("No protocol-based rejection is enabled")!=std::string::npos,"DSP limits hidden");
    require(!inference.snapshot().enabled,"DSP rendering started worker");
    stft_mode=true;state.page=Page::ModelInference;frame(true);
    require(text.find("Colour range")!=std::string::npos,"STFT preview missing");
    stft_result.current=false;frame(true);
    require(text.find("Historical / stale")!=std::string::npos,"STFT staleness hidden");
    stft_result.current=true;
    state.scale=1;apply_theme();io.DisplaySize={1600,1000};
    state.page=argc<=2 ? Page::Overview : std::string(argv[2])=="rf" ? Page::RfMonitor : Page::ModelInference;
    frame();frame();
    const auto start=std::chrono::steady_clock::now();for(int i=0;i<120;++i)frame();
    std::cout<<"Shell software-render average ms/frame: "<<std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()/120<<'\n';
    if(argc>1){glFinish();std::vector<unsigned char> bytes(1600*1000*3);glPixelStorei(GL_PACK_ALIGNMENT,1);glReadPixels(0,0,1600,1000,GL_RGB,GL_UNSIGNED_BYTE,bytes.data());std::ofstream out(argv[1],std::ios::binary);out<<"P6\n1600 1000\n255\n";for(int y=999;y>=0;--y)out.write(reinterpret_cast<const char*>(bytes.data()+y*1600*3),1600*3);}
    rfmon::ml::release_preview_texture();
    ImGui_ImplOpenGL3_Shutdown();ImGui::DestroyContext();eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);eglDestroyContext(display,context);eglDestroySurface(display,surface);eglTerminate(display);
    std::cout<<"Production navigation, warning visibility, explicit command and scale isolation: PASS\n";
}
