#include "xrfg/benchmark_suite.hpp"
#include "xrfg/benchmark_view_extent.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <stdexcept>
#include <set>
#include <tuple>
#include <limits>
using namespace xrfg::autonomous;
void check(bool condition,const char* text) {if(!condition)throw std::runtime_error(text);}

void automatic_choice_rules() {
    const auto s=[](double fps,double latency,double fps_range=2,double latency_range=2) {
        return BenchmarkScore{fps,latency,fps_range,latency_range,true};
    };
    check(!benchmark_best({}),"empty results never invent a winner");
    check(benchmark_best({s(90,60),s(88.99,20)})==0,"more than one FPS loss is not hidden by low latency");
    check(benchmark_best({s(90,60),s(89,40)})==1,"one FPS is equivalent, so choose lower latency");
    check(benchmark_best({s(90,40,8),s(89.5,43,1)})==1,"within five ms prefer stable FPS range");
    check(benchmark_best({s(90,40,8),s(89.5,45.01,1)})==0,"stability cannot hide more than five ms latency");
    check(benchmark_best({s(90,40,2,8),s(90,41,2,1)})==1,"equal FPS ranges use latency range");
    check(benchmark_best({s(90,40),s(90,39)})==1,"identical stability chooses exact lower latency");
    check(benchmark_best({s(90,40),s(89.5,40)})==0,"remaining tie chooses exact higher FPS");
    check(benchmark_best({s(90,40),s(89.1,35),s(88.2,30)})==1,"near-tie chains cannot drift below global FPS tolerance");
    check(benchmark_best({s(90,40,5),s(90,41.5,4),s(90,46,1)})==1,"latency tolerance stays anchored to the global minimum");
    BenchmarkSamples data;data.fps={89,90,91};data.latency={39,40,41};
    const auto score=benchmark_score(data,true);
    check(score.valid && score.fps==90 && score.latency==40 && score.fps_range==2 && score.latency_range==2,
        "ranking uses the measured mean FPS, median latency and complete min-max ranges");
    check(!benchmark_score(data,false).valid,"failed and partial measurements cannot win");
    data.fps={90};check(!benchmark_score(data,true).valid,"single sample does not establish stability");
    data.fps={89,90};data.latency.clear();check(!benchmark_score(data,true).valid,"missing estimated latency cannot win");
    data.latency={39,40};data.fps[1]=std::numeric_limits<double>::quiet_NaN();
    check(!benchmark_score(data,true).valid,"nonfinite metrics cannot win");
    data.fps={0,0};check(!benchmark_score(data,true).valid,"zero delivered FPS cannot win");
    std::vector<BenchmarkScore> reordered{s(90,60),s(89.5,40),s(89.8,41,1)};
    for(unsigned i=0;i<reordered.size();++i) {
        const auto best=benchmark_best(reordered);check(best && reordered[*best].latency==41,"ranking does not depend on trial ordering");
        std::rotate(reordered.begin(),reordered.begin()+1,reordered.end());
    }
}
void quality_choice_rules() {
    const auto score=[](double fps,double latency,int shading=0,unsigned side=4100,double hz=90,bool afw=false,bool vectors=false) {
        BenchmarkScore s{fps,latency,2,2,true};s.shading=shading;s.eye_long_side=side;s.display_hz=hz;s.afw_only=afw;s.vectors=vectors;return s;
    };
    check(benchmark_best({score(70,40),score(90,40,4,2999)},true)==1,"half quality is allowed when full misses threshold");
    check(benchmark_best({score(70,40),score(95,40,8,4000)},true)==0,"retired 4x4 shading is excluded");
    check(benchmark_best({score(81,90),score(89,20,4)},true)==0,"full quality at 90 percent Hz wins despite lower FPS and higher latency");
    check(benchmark_best({score(80.99,90),score(89,20,4)},true)==1,"full quality below 90 percent does not override performance");
    check(benchmark_best({score(108,90,0,4100,120),score(119,20,4,4100,120)},true)==0,"quality preference follows actual refresh, not a fixed FPS cap");
    check(benchmark_best({score(81,90,0,4100,0),score(90,20,4,4100,0)},true)==1,"unknown refresh cannot trigger a relative preference");
    check(benchmark_best({score(81,90,0,4100,90,true),score(90,20)},true)==0,"OSR-only at 90 percent overrides full-refresh generation");
    check(benchmark_best({score(80.99,90,0,4100,90,true),score(90,20)},true)==1,"OSR-only below 90 percent cannot override refresh lock");
    check(benchmark_best({score(81,20,0,4100,90,true),score(90,30)},false)==0,"confirmed reconstruction-only priority applies in every suite");
    check(benchmark_best({score(81,20,0,4100,0,true),score(90,30)},true)==1,"unknown refresh never enables reconstruction-only priority");
}
#include "benchmark_cadence_tests.inc"
#include "exhaustive_independent_plan_tests.inc"
int main() {
    const auto root=std::filesystem::temp_directory_path()/(L"ofxr-suite-"+std::to_wstring(GetCurrentProcessId()));
    SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR",root.c_str());
    try {
        automatic_choice_rules();quality_choice_rules();cadence_choice_rules();
        check(benchmark_duration_ms()==10000 && benchmark_measure_ms()==7500 && benchmark_memory_request_ms()==8500,
            "Independent timing is 2.5 seconds settling + 7.5 measured, with memory request at 8.5s");
        exhaustive_independent_plan_cases();

        auto normal=BenchmarkScore{81,60,1,1,true};normal.display_hz=90;normal.osr=true;normal.afw_only=true;
        auto cheap=normal;cheap.fps=89;cheap.latency=20;cheap.osr_lower_quality=true;
        check(benchmark_best({normal,cheap},true)==0,"normal OSR wins over faster when both reconstruction-only results qualify 90 percent");
        normal.fps=80;check(benchmark_best({normal,cheap},true)==1,"faster OSR can win when normal misses 90 percent");
        auto optical=BenchmarkScore{90,40,1,1,true};optical.display_hz=90;optical.fps_min=89.999;
        auto rife=optical;rife.rife=true;rife.latency=43;
        auto vector=rife;vector.rife=false;vector.vectors=true;
        check(benchmark_best({optical,rife})==1,"RIFE wins within 5ms over other non-vectors");
        check(benchmark_best({optical,rife,vector})==2,"native vectors precede RIFE within 5ms");
        rife.latency=45.01;vector.latency=45.01;
        check(benchmark_best({optical,rife,vector})==0,"no route preference exceeds 5ms");
        rife.latency=40;rife.fps_min=60;
        check(!benchmark_at_refresh(rife) && benchmark_best({rife,optical})==1,"median 90 with a deep drop loses stable full refresh");
        optical.display_hz=120;optical.fps=120;optical.fps_min=119.999;
        check(benchmark_at_refresh(optical),"full-refresh stability follows headset Hz");
        std::cout<<"Unified Stereo/AER/OSR benchmark plans, Radeon FidelityFX, fail-fast, stop-at-refresh, cadence and selection rules PASS\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
