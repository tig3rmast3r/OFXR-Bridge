void exhaustive_independent_plan_cases() {
    for(bool full:{false,true})for(bool aer_osr:{false,true})for(bool aer:{false,true})for(int quality:xrfg::kRifeResolutions) {
        const auto opts=aer_osr ? benchmark_preset_aer_osr(true,true)
            : (full ? benchmark_preset_complete(aer) : benchmark_preset_optical(aer));
        const auto plan=benchmark_execution_plan(opts,quality,0x10de,false,aer_osr,4,4);
        check(plan.size()==std::size_t(aer_osr?25:aer?(full?11:5):(full?14:7)),"exhaustive suite exact supported maximum");
        std::set<std::tuple<int,int,int,bool,int,int>> seen;
        std::set<int> methods;unsigned osr_refs{},aer_refs{};
        Settings original;original.advanced_mode=true;original.independent_pacing=true;original.ofr_enabled=aer;
        original.afw_mode=3;original.luke_osr=2;original.nr_enabled=true;original.ofr_swap=true;
        original.rife_model=2; // RIFE 4.6 must be preserved, not forced to 4.4
        original.pacing_mode=1;original.increase_buffer=true;original.lower_vram=original.separate_synthesis=1;
        const auto other_end = aer_osr ? std::find_if(plan.begin(), plan.end(),
            [](const auto& step) { return step.generation == 4; }) : plan.end();
        check(std::is_sorted(plan.begin(), other_end, [](const auto& a, const auto& b) {
            return a.multiplier < b.multiplier;
        }), "preserve tier order outside the AER+OSR RIFE block");
        if (aer_osr) {
            std::vector<std::tuple<int,int,int>> rife_order;
            for (auto trial = other_end; trial != plan.end(); ++trial) {
                check(trial->generation == 4, "AER+OSR measures every RIFE trial in one block");
                rife_order.emplace_back(trial->aer, trial->multiplier, trial->osr_lower_quality);
            }
            check(rife_order == std::vector<std::tuple<int,int,int>>{
                {1,2,-1}, {1,4,-1}, {0,2,0}, {0,2,1}, {0,3,0}, {0,3,1}, {0,4,0}, {0,4,1}
            }, "AER+OSR RIFE keeps AER together and pairs OSR variants at the same multiplier");

            const auto columns = benchmark_export_plan(opts,quality,0x10de,false,true);
            check(columns.size() == plan.size() && columns[4].generation == 4 &&
                std::is_sorted(columns.begin(), columns.end(), [](const auto& a, const auto& b) {
                    return a.multiplier < b.multiplier;
                }), "AER+OSR execution order does not move the CSV columns");
        }
        for(const auto& step:plan) {
            check(seen.emplace(step.generation,step.backend,step.multiplier,step.disabled,step.osr_lower_quality,step.aer).second,"no duplicate method/multiplier/reconstruction combinations");
            if(step.generation==0 || step.generation==3)check(step.backend==1,"NVIDIA default excludes FidelityFX");
            if(step.afw) {
                check(aer_osr && step.afw==3 && step.osr==2 && !step.aer,"only OSR reconstruction; no AFW or OSR+AER");
                check(step.generation==0 || step.generation==4,"Luke OSR excludes Hybrid/DLSS-G/FSR");
                if(step.disabled)++osr_refs;
            } else if(step.disabled && step.aer)++aer_refs;
            if(step.aer)check(step.multiplier!=3,"AER skips unsupported 3X");
            if(step.generation==4)check(step.rife_quality==quality,"one user-selected RIFE quality in every mode");
            const auto applied=benchmark_settings(original,step);
            check(applied.ofr_enabled==bool(step.aer) && applied.afw_mode==step.afw,"trial explicitly sets AER and reconstruction mode");
            check(applied.independent_pacing && applied.nr_enabled && applied.ofr_swap && applied.pacing_mode==original.pacing_mode &&
                applied.increase_buffer==original.increase_buffer && applied.lower_vram==original.lower_vram,"NR and dormant pacing/swap preferences retained");
            if(step.generation==4)check(applied.rife_model==2,"user-selected RIFE model is preserved");
            if(!step.disabled)check(generation_multiplier(applied)==step.multiplier,"requested multiplier reaches provider");
            methods.insert(step.generation);
        }
        if(aer_osr)check(osr_refs==2 && aer_refs==1 && methods==std::set<int>({0,1,2,3,4}),"AER+OSR includes both OSR-alone references and full raw AER");
        if(full && aer)check(std::any_of(plan.begin(),plan.end(),[](const auto& s){return s.aer && s.generation==3;}),"Hybrid+AER retained");
    }
    // UEVR AFR OSR includes OSR+Hybrid (2 variants * 3 tiers = +6 steps over Luke's 25 -> 31).
    {
        const auto opts=benchmark_preset_aer_osr(true,true);
        const auto uevr_plan=benchmark_execution_plan(opts,18,0x10de,true,true,4,4);
        check(uevr_plan.size()==31,"UEVR AFR OSR adds OSR+Hybrid across 2X/3X/4X");
        const auto osr_hybrid=std::count_if(uevr_plan.begin(),uevr_plan.end(),[](const auto& s){return s.afw==3 && s.generation==3;});
        check(osr_hybrid==6,"UEVR OSR tests Hybrid on Normal and Faster across 2X/3X/4X");
    }
    // Radeon natively emits FidelityFX for OpticalFlow and Hybrid, and omits DLSS-G.
    {
        const auto opts=benchmark_preset_complete(false);
        const auto radeon_plan=benchmark_execution_plan(opts,18,0x1002,false,false,4,0);
        check(std::any_of(radeon_plan.begin(),radeon_plan.end(),[](const auto& s){return !s.disabled && s.generation==0 && s.backend==0;}),"Radeon includes FidelityFX OpticalFlow");
        check(std::any_of(radeon_plan.begin(),radeon_plan.end(),[](const auto& s){return !s.disabled && s.generation==3 && s.backend==0;}),"Radeon includes FidelityFX Hybrid");
        check(std::none_of(radeon_plan.begin(),radeon_plan.end(),[](const auto& s){return !s.disabled && s.generation==2;}),"Radeon excludes DLSS-G");
    }
    // DLSS-G 2X cap and late capability updates.
    auto capped=benchmark_execution_plan(benchmark_preset_complete(false),18,0x10de,false,false,4,2);
    check(capped.size()==12,"DLSS-G 2X cap removes only its unsupported higher stereo tiers");
    check(benchmark_execution_plan(benchmark_preset_complete(true),18,0x10de,false,false,4,2).size()==11,"AER 4X second stage remains available with native 2X cap");
    auto plan=benchmark_execution_plan(benchmark_preset_complete(false),18,0x10de,false,false,4,4);
    const auto first=plan.front().label;benchmark_limit_independent(plan,1,2,2,false);
    check(plan.front().label==first && plan.size()==10,"late capability changes preserve completed prefix");
    // Early refresh stop prunes 3X/4X tiers once 2X locks headset refresh.
    {
        auto prune_plan=benchmark_execution_plan(benchmark_preset_complete(false),18,0x10de,false,false,4,4);
        BenchmarkScore locked{90,30,0.1,0.1,true};locked.display_hz=90;locked.fps_min=89.999;locked.triple=false;
        benchmark_prune_if_at_refresh(prune_plan,2,{locked});
        check(std::none_of(prune_plan.begin()+2,prune_plan.end(),[](const auto& s){return !s.disabled && s.multiplier>=3;}),"stop_at_refresh prunes 3X/4X once 2X locks refresh");
    }
    // Fail-fast terminal failure detection.
    {
        Settings dlssg;dlssg.enabled=true;dlssg.frame_generation=2;dlssg.frame_multiplier=3;dlssg.triple_frame_gen=true;
        RuntimeStatus rt{};rt.generation_state=GenerationState::unavailable;
        check(benchmark_terminal_failure_reason(dlssg,rt,false,false)!=nullptr,"unavailable DLSS-G triggers fail-fast");
        rt.generation_state=GenerationState::multi_frame_unsupported;
        check(benchmark_terminal_failure_reason(dlssg,rt,true,true)!=nullptr,"multi_frame_unsupported on 3X triggers fail-fast");
        dlssg.frame_multiplier=2;dlssg.triple_frame_gen=false;
        check(benchmark_terminal_failure_reason(dlssg,rt,true,true)==nullptr,"multi_frame_unsupported on 2X does not fail-fast");
        Settings hybrid;hybrid.enabled=true;hybrid.frame_generation=3;
        rt.generation_state=GenerationState::missing_motion;
        check(benchmark_terminal_failure_reason(hybrid,rt,true,false)!=nullptr,"Hybrid missing_motion without vectors triggers fail-fast");
        check(benchmark_terminal_failure_reason(hybrid,rt,true,true)==nullptr,"Hybrid with confirmed vectors does not fail-fast");
    }
    check(benchmark_mean({10,20,60})==30,"CSV latency mean is arithmetic mean, not median");
}
