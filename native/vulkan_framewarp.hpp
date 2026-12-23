// Source-only prime renderer. The graphics queue orders history writes,
// prediction reads and optional presentation. WGC leases never enter this ring.
struct Warp {
    SharedImage real[3],guide,flow,predicted;
    Buffer votes;
    // Paired audit only. Original and reconstructed attachments share
    // the same ring index, command stream, timestamps and lifetime.
    SharedImage original[3],rawGuide,rawFlow;
    Buffer rawVotes;
    VkDescriptorSet rawSet{},seedSet{};
    bool seedResident=false,seedPrepared=false;
    unsigned fieldDemand=0; // low three bits track the last eligible triplets
    VkPipeline compactSearch{},compactCheck{};
    VkPipeline camera{},reduceCamera{},captureGuide{};
    bool guideResident=false;
    bool enhanced[3]{};
    unsigned activeTriplet=0;
    VkDescriptorSetLayout bindings{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet set{};
    VkPipelineLayout layout{};
    VkPipeline luma{},search{},resolve{},precheck{},approved{},coarse{},recenter{},wideAudit{};
    bool checkingMotion=false;
    unsigned supported=0;
    unsigned motionSkips=0,idleInputs=0,lowVotes=0;
    uint64_t voteOrdinal=0;
    size_t motionRow=SIZE_MAX;
    VkSampler linear{},match{},cubic{};
    VkCommandBuffer cmd{};
    VkFence done{};
    VkSemaphore available{};
    VkQueryPool timestamps{};
    bool reusedGuide=false;
    unsigned motionCooldown=0;
    uint64_t mask=0,attempt=0,lastComputed=0;
    uint32_t x=0,y=0,tiles=0,head=0,valid=0;
    double tick=0,arrival=0,last=0,interval=0,prior=0,period=0;
    unsigned quiet=0,skip=0,steady=0,drawMisses=0;
    double lastArrival=0,clockAt=0,arrivalGap=0,costMs=3;
    // Only the real presentation worker touches the prediction slot.
    Sample stamp{},probeStamp{};
    VkCommandBuffer probeCmd{};
    VkQueryPool probePool{};
    VkFence probeDone{};
    size_t probeRow=SIZE_MAX;
    double budget=0,reserved=0,serviceMs=0,queueAt=0;
    double drawFloor=0,drawAt=0;
    bool drawSkipped=false;
    bool congested=false;
    unsigned outcome=0,pressure=0;
    bool initialized=false;
} warp;

void destroyWarp() {
    auto& w=warp;
    if(w.descriptors) vkDestroyDescriptorPool(dev,w.descriptors,nullptr);
    for(auto pipeline:{w.compactSearch,w.compactCheck,w.luma,w.search,w.resolve,w.precheck,w.approved,w.coarse,w.recenter,w.wideAudit,w.camera,w.reduceCamera,w.captureGuide}) if(pipeline) vkDestroyPipeline(dev,pipeline,nullptr);
    if(w.layout) vkDestroyPipelineLayout(dev,w.layout,nullptr);
    if(w.bindings) vkDestroyDescriptorSetLayout(dev,w.bindings,nullptr);
    for(auto s:{w.linear,w.match,w.cubic}) if(s) vkDestroySampler(dev,s,nullptr);
    if(w.probeDone) vkDestroyFence(dev,w.probeDone,nullptr);
    if(w.probePool) vkDestroyQueryPool(dev,w.probePool,nullptr);
    if(w.done) vkDestroyFence(dev,w.done,nullptr);
    if(w.available) vkDestroySemaphore(dev,w.available,nullptr);
    if(w.timestamps) vkDestroyQueryPool(dev,w.timestamps,nullptr);
    for(auto& i:w.real) destroyImage(i);
    destroyImage(w.guide); destroyImage(w.flow); destroyImage(w.predicted);
    for(auto& i:w.original) destroyImage(i);
    destroyImage(w.rawGuide); destroyImage(w.rawFlow);
    for(auto* v:{&w.votes,&w.rawVotes}){
        if(v->mapped) vkUnmapMemory(dev,v->mem);
        if(v->handle) vkDestroyBuffer(dev,v->handle,nullptr);
        if(v->mem) vkFreeMemory(dev,v->mem,nullptr);
    }
}

struct WarpParams {int width,height,scale; float lead; int reuse,head; float priorRatio; int testDx;};
void initWarp(VkPhysicalDevice pd,uint32_t bits) {
    if(!bits || !direct || width<96 || height<96 || width>4096 || height>4096)
        throw std::runtime_error("Unsupported framewarp extent or queue");
    auto& w=warp;
    w.x=(width+1)/2; w.y=(height+1)/2;
    w.tiles=((width+15)/16)*((height+15)/16);
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    vkGetPhysicalDeviceProperties2(pd,&props);
    w.tick=props.properties.limits.timestampPeriod*1e-6;
    w.mask=~uint64_t(0)>>(64-bits);
    VkFormatProperties fmt{};
    vkGetPhysicalDeviceFormatProperties(pd,VK_FORMAT_R16G16B16A16_SFLOAT,&fmt);
    if(!(fmt.optimalTilingFeatures&VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
        throw std::runtime_error("No scRGB linear sampling");
    VkImageUsageFlags usage=VK_IMAGE_USAGE_SAMPLED_BIT|
        (trial.historyTarget?VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT:VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if(trial.historyTarget && verification.handle) usage|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    for(auto& i:w.real) makeTile(i,width,height,usage);
    const uint32_t cols=(w.x+7)/8,rows=(w.y+7)/8;
    auto fields=[&](SharedImage& guide,SharedImage& flow) {
        makeTile(guide,w.x*3,w.y+((trial.warpHierarchy || trial.warpGuided || trial.warpField)?(w.y+1)/2:0),VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|
                 VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM,VK_FORMAT_R8_UNORM);
        makeTile(flow,trial.warpHierarchy?2*cols:cols,rows+(trial.warpHierarchy?(rows+1)/2:trial.warpField?(rows+7)/8:0),
                 VK_IMAGE_USAGE_STORAGE_BIT);
    };
    fields(w.guide,w.flow);
    makeTile(w.predicted,width,height,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const bool precheck=trial.warpQueue==3;
    // Votes, indirect arguments, support, wide support, rejection codes, camera anchors.
    const auto bytes=trial.warpGuided?(4*w.tiles+4+132)*4:(w.tiles+(precheck?4:0)+(trial.warpSupport?w.tiles:0)+
                      (trial.warpHierarchy?w.tiles:0)+(trial.warpPair?w.tiles+128:0))*4;
    allocate(w.votes,bytes,false,false,precheck);
    if(trial.warpPair) {
        for(auto& i:w.original) makeTile(i,width,height,usage);
        fields(w.rawGuide,w.rawFlow);
        allocate(w.rawVotes,bytes,false,false,true);
    }
    if(trial.fieldCompare) {
        // Same guide and three enhanced frames. Only the field and votes differ.
        makeTile(w.rawFlow,cols,rows,VK_IMAGE_USAGE_STORAGE_BIT);
        allocate(w.rawVotes,bytes,false,false,true);
    }
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter=si.minFilter=VK_FILTER_LINEAR;
    check(vkCreateSampler(dev,&si,nullptr,&w.linear),"warp linear");
    if(trial.fieldCubic){
        VkPhysicalDeviceImageViewImageFormatInfoEXT view{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_IMAGE_FORMAT_INFO_EXT,nullptr,VK_IMAGE_VIEW_TYPE_2D};
        VkPhysicalDeviceImageFormatInfo2 source{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&view,
            VK_FORMAT_R16G16B16A16_SFLOAT,VK_IMAGE_TYPE_2D,VK_IMAGE_TILING_OPTIMAL,usage};
        VkFilterCubicImageViewImageFormatPropertiesEXT filter{
            VK_STRUCTURE_TYPE_FILTER_CUBIC_IMAGE_VIEW_IMAGE_FORMAT_PROPERTIES_EXT};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&filter};
        check(vkGetPhysicalDeviceImageFormatProperties2(pd,&source,&properties),"warp cubic format");
        if(!filter.filterCubic) throw std::runtime_error("No cubic scRGB history sampling");
        si.magFilter=si.minFilter=VK_FILTER_CUBIC_EXT;
        check(vkCreateSampler(dev,&si,nullptr,&w.cubic),"warp cubic");
    }
    si.magFilter=si.minFilter=VK_FILTER_NEAREST;
    si.flags=VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
    si.unnormalizedCoordinates=VK_TRUE;
    VkSamplerBlockMatchWindowCreateInfoQCOM wi{VK_STRUCTURE_TYPE_SAMPLER_BLOCK_MATCH_WINDOW_CREATE_INFO_QCOM,
        nullptr,{9,9},VK_BLOCK_MATCH_WINDOW_COMPARE_MODE_MIN_QCOM};
    si.pNext=&wi;
    check(vkCreateSampler(dev,&si,nullptr,&w.match),"warp gather");
    VkDescriptorSetLayoutBinding bindings[9]{};
    for(uint32_t i=0;i<8;i++)
        bindings[i]={i,i==7?VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:(i<3||i==4)?
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    bindings[8]={8,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo bi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,nullptr,0,trial.warpField?9u:8u,bindings};
    check(vkCreateDescriptorSetLayout(dev,&bi,nullptr,&w.bindings),"warp bindings");
    VkDescriptorPoolSize counts[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,trial.warpField?5u:4u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,nullptr,0,1,3,counts};
    if(trial.warpPair || trial.warpField) {
        pi.maxSets=trial.fieldCompare?3:2;
        for(auto& c:counts) c.descriptorCount*=pi.maxSets;
    }
    check(vkCreateDescriptorPool(dev,&pi,nullptr,&w.descriptors),"warp pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,nullptr,w.descriptors,1,&w.bindings};
    check(vkAllocateDescriptorSets(dev,&ai,&w.set),"warp descriptors");
    if(trial.warpPair || trial.fieldCompare) check(vkAllocateDescriptorSets(dev,&ai,&w.rawSet),"original descriptors");
    VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(WarpParams)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,nullptr,0,1,&w.bindings,1,&constants};
    check(vkCreatePipelineLayout(dev,&li,nullptr,&w.layout),"warp layout");
    if(trial.warpCapture) {
        if(trial.warpField) {
            compile(w.captureGuide,"main",warpCapturePyramid_spv);
            compile(w.coarse,"main",warpSeeds_spv,w.layout);
            // Immutable while graphics slots and the prediction slot overlap.
            check(vkAllocateDescriptorSets(dev,&ai,&w.seedSet),"regional seed descriptors");
            VkDescriptorImageInfo src{w.match,w.guide.view,VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo dst{VK_NULL_HANDLE,w.flow.view,VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[]={
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,w.seedSet,4,0,1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&src},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,w.seedSet,5,0,1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&dst}};
            vkUpdateDescriptorSets(dev,2,writes,0,nullptr);
        } else if(trial.warpGuided) {
            compile(w.captureGuide,"main",warpCapturePyramid_spv);
            compile(w.camera,"main",warpCamera_spv,w.layout);
            compile(w.reduceCamera,"main",warpReduce_spv,w.layout);
        } else compile(w.captureGuide,"main",warpCapture_spv);
        for(auto& slot:slots) {
            VkDescriptorImageInfo image{VK_NULL_HANDLE,w.guide.view,VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,slot.set,5,0,1,
                                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&image};
            vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
        }
    } else if(trial.warpHierarchy) {
        compile(w.luma,"main",warpPyramid_spv,w.layout);
        if(trial.warpPair) {
            compile(w.camera,"main",warpCamera_spv,w.layout);
            compile(w.coarse,"main",warpTraceCoarse_spv,w.layout);
            compile(w.recenter,"main",warpTraceRecenter_spv,w.layout);
        } else {
            compile(w.coarse,"main",warpCoarse_spv,w.layout);
            compile(w.recenter,"main",warpRecenter_spv,w.layout);
        }
        compile(w.wideAudit,"main",warpWideAudit_spv,w.layout);
    } else compile(w.luma,"main",warpGuide_spv,w.layout);
    if(trial.fieldCompare) {
        compile(w.compactSearch,"main",warpSearch_spv,w.layout);
        if(verification.handle) compile(w.compactCheck,"main",warpCompactCheck_spv,w.layout);
        else compile(w.compactCheck,"main",warpPrecheckAudit_spv,w.layout);
    }
    if(trial.fieldAdaptive) compile(w.search,"main",warpAdaptive_spv,w.layout);
    else if(trial.warpField) compile(w.search,"main",warpField_spv,w.layout);
    else if(trial.warpGuided) compile(w.search,"main",warpGuided_spv,w.layout);
    else if(trial.warpPair) compile(w.search,"main",warpTraceSearch_spv,w.layout);
    else if(trial.warpPatch) compile(w.search,"main",warpSearchPatch_spv,w.layout);
    else compile(w.search,"main",warpSearch_spv,w.layout);
    if(trial.fieldCubic) compile(w.precheck,"main",warpCubicPrecheck_spv,w.layout);
    else if(trial.warpField) compile(w.precheck,"main",warpFieldPrecheck_spv,w.layout);
    else if(trial.warpSupport) compile(w.precheck,"main",warpPrecheckAudit_spv,w.layout);
    else if(precheck) compile(w.precheck,"main",warpPrecheck_spv,w.layout);
    if(trial.fieldCubic){
        if(verification.handle) compile(w.resolve,"main",warpCubicCheck_spv,w.layout);
        else {
            compile(w.resolve,"main",warpCubicAudit_spv,w.layout);
            compile(w.approved,"main",warpCubicApproved_spv,w.layout);
        }
    } else if(trial.warpField){
        if(verification.handle) compile(w.resolve,"main",warpFieldCheck_spv,w.layout);
        else {
            compile(w.resolve,"main",warpFieldAudit_spv,w.layout);
            compile(w.approved,"main",warpFieldApproved_spv,w.layout);
        }
    } else if(verification.handle) compile(w.resolve,"main",warpCheck_spv,w.layout);
    else {
        if(trial.warpSupport) compile(w.resolve,"main",warpOutputAudit_spv,w.layout);
        else compile(w.resolve,"main",warpOutput_spv,w.layout);
        if(precheck) compile(w.approved,"main",warpApproved_spv,w.layout);
    }
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
    check(vkAllocateCommandBuffers(dev,&ca,&w.cmd),"warp command");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,nullptr,VK_FENCE_CREATE_SIGNALED_BIT};
    check(vkCreateFence(dev,&fi,nullptr,&w.done),"warp fence");
    VkSemaphoreCreateInfo sm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    check(vkCreateSemaphore(dev,&sm,nullptr,&w.available),"warp acquire");
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType=VK_QUERY_TYPE_TIMESTAMP; qi.queryCount=warpQueryCount();
    check(vkCreateQueryPool(dev,&qi,nullptr,&w.timestamps),"warp timestamps");
    if(trial.warpProbe) {
        qi.queryCount=1;
        check(vkCreateQueryPool(dev,&qi,nullptr,&w.probePool),"Framewarp marker pool");
        check(vkCreateFence(dev,&fi,nullptr,&w.probeDone),"Framewarp marker fence");
        check(vkAllocateCommandBuffers(dev,&ca,&w.probeCmd),"Framewarp marker command");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(w.probeCmd,&begin),"Framewarp marker begin");
        vkCmdResetQueryPool(w.probeCmd,w.probePool,0,1);
        vkCmdWriteTimestamp(w.probeCmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,w.probePool,0);
        check(vkEndCommandBuffer(w.probeCmd),"Framewarp marker end");
    }
}

static constexpr auto warpRead=VK_ACCESS_SHADER_READ_BIT,warpWrite=VK_ACCESS_SHADER_WRITE_BIT;
static constexpr auto warpCompute=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,warpTransfer=VK_PIPELINE_STAGE_TRANSFER_BIT;
static constexpr auto warpGeneral=VK_IMAGE_LAYOUT_GENERAL;
void warpBarrier(VkCommandBuffer cmd,VkImage image,VkImageLayout old,VkImageLayout next,
                 VkPipelineStageFlags before,VkAccessFlags src,VkPipelineStageFlags after,VkAccessFlags dst) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,src,dst,old,next,
        VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,image,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(cmd,before,after,0,0,nullptr,0,nullptr,1,&b);
}
void warpCopy(VkCommandBuffer cmd,VkImage src,VkImage dst) {
    VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    VkImageCopy copy{layer,{},layer,{},{width,height,1}};
    vkCmdCopyImage(cmd,src,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
}
uint32_t warpQueryCount() const { return trial.warpStages?6u:2u; }
// The timestamps survive a WGC interruption. Retire them before reusing
// the single command buffer. A late host poll is never counted as GPU work.
void recordWarpSupport(uint64_t id,const uint32_t* votes,uint32_t changed,bool pass,bool wide=false,bool raw=false) {
    const auto& w=warp;
    const auto* flags=votes+w.tiles+4+(wide?w.tiles:0);
    const unsigned cols=(width+15)/16,rows=(height+15)/16;
    unsigned count[8]{},peak=0;
    // Reduce in the same non-overlapping regions as the GPU precheck.
    for(unsigned y=0;y<rows;y+=8) for(unsigned x=0;x<cols;x+=8) {
        unsigned region=0;
        for(unsigned j=y;j<std::min(y+8,rows);++j)
            for(unsigned i=x;i<std::min(x+8,cols);++i) {
                const uint32_t bits=flags[j*cols+i];
                region+=bits&1u;
                for(int k=0;k<8;++k) count[k]+=(bits>>k)&1u;
            }
        peak=std::max(peak,region);
    }
    if(wide) {
        // The wide field copies every positive original vector. Losing
        // original votes would indicate a field addressing or visibility bug.
        if(count[0]<changed || (pass && 20u*count[0]<w.tiles && peak<12))
            throw std::runtime_error("Hierarchy lost existing motion support");
        changed=count[0];
    } else if(changed!=count[0] || pass!=(20u*changed>=w.tiles || peak>=12))
        throw std::runtime_error("Framewarp motion summary disagrees with GPU verdict");
    const double temporal=w.motionRow==SIZE_MAX?-1.:direct->warpSuitability[w.motionRow][7];
    auto& rowsOut=raw?(wide?direct->warpRawWideRows:direct->warpRawRows):
                      (wide?direct->warpWideRows:direct->warpSupportRows);
    rowsOut.push_back({double(id),double(w.tiles),double(count[1]),double(count[2]),
        double(count[3]),double(count[4]),double(changed),double(peak),double(count[5]),
        double(count[6]),double(count[7]),temporal});
}
// Reduce the trace after its fence. Neither tile data nor anchor vectors
// leave this process. Each row describes one attempted triplet.
void recordWarpPair(uint64_t id,const uint32_t* votes,bool raw) {
    auto& w=warp;
    const auto* trace=votes+3*w.tiles+4;
    std::array<uint64_t,22> counts{id};
    for(unsigned i=0;i<w.tiles;i++) {
        unsigned wide=trace[i]&255,local=trace[i]>>8;
        if(wide>14 || local>6 || (!wide)!=(!local))
            throw std::runtime_error("Invalid Framewarp rejection trace");
        ++counts[1+wide];
        if(local) ++counts[15+local];
    }
    (raw?direct->warpRawReasons:direct->warpReasons).push_back(counts);
    // Densest translation cluster within four full-size pixels. Prefer
    // agreement over both intervals, then the larger current-frame set.
    const auto* anchors=trace+w.tiles;
    auto x=[](unsigned v){return 2*(int(v&255)-65);};
    auto y=[](unsigned v){return 2*(int((v>>8)&255)-25);};
    int valid=0,edge=0,best=0,stable=0,coverage=0;
    double dx=0,dy=0;
    for(unsigned i=0;i<128;i++) {
        auto a=anchors[i];
        if(!a) continue;
        ++valid;
        if(std::abs(x(a))==128 || std::abs(y(a))==48) ++edge;
        int n=0,k=0,sx=0,sy=0,mask=0;
        for(unsigned j=0;j<128;j++) {
            auto b=anchors[j];
            if(!b || std::abs(x(a)-x(b))>4 || std::abs(y(a)-y(b))>4) continue;
            ++n;
            if(b&(1u<<16)) {
                ++k; sx+=x(b); sy+=y(b);
                mask|=1<<((j%16)/8+2*(j/64));
            }
        }
        if(k>stable || (k==stable && n>best)) {
            best=n; stable=k;
            dx=k?double(sx)/k:0.; dy=k?double(sy)/k:0.;
            coverage=0;
            for(;mask;mask&=mask-1) ++coverage;
        }
    }
    const bool confident=stable>=16 && 2*stable>=valid && coverage>=3;
    (raw?direct->warpRawCamera:direct->warpCamera).push_back({double(id),double(w.activeTriplet),
        double(valid),double(best),double(stable),double(coverage),dx,dy,double(edge),double(confident)});
}
void collectWarpTime(const uint64_t* ticks) {
    auto& w=warp;
    auto& s=w.stamp;
    if(!s.id) return;
    const double observed=submitTime()-s.proxy;
    const double deviation=double(s.deviation)*1e-6;
    const double gpu=double((ticks[1]-ticks[0])&w.mask)*w.tick;
    const double start=double(s.cpu)*qpcMs+double((ticks[0]-s.device)&w.mask)*w.tick;
    const double delay=start-s.proxy;
    // Include the API submission and driver in this estimate. Ignore clock
    // samples that fail causality within the reported calibration uncertainty.
    const bool valid=deviation<.25 && delay>=-deviation-.01 &&
                     delay+gpu<=observed+deviation+.01 && gpu>0 && observed<2000;
    if(direct->warpTiming.size()<90000)
        direct->warpTiming.push_back({double(s.id),valid?std::max(0.,delay):-1.,gpu,observed,
                                      deviation,w.budget,w.reserved,double(w.outcome)});
    if(w.checkingMotion) {
        ++direct->warpChecks;
        if(!verification.handle && !static_cast<const uint32_t*>(w.votes.mapped)[w.tiles+1])
            ++direct->warpAvoided;
    }
    if(w.motionRow!=SIZE_MAX || trial.warpStages) {
        // Score every attempted decision, even when the next capture won.
        // A bypassed precheck wrote individual votes instead of the summary.
        const auto* votes=static_cast<const uint32_t*>(w.votes.mapped);
        bool pass=false;
        uint32_t changed=0;
        if(w.checkingMotion) {
            changed=votes[w.tiles];
            pass=votes[w.tiles+1]!=0;
        } else {
            for(uint32_t i=0;i<w.tiles;++i) changed+=votes[i]&1u;
            pass=20u*changed>=w.tiles || (changed>=12 && localSupport(votes));
        }
        if(trial.warpStages && direct->warpStageTiming.size()<90000) {
            if(trial.warpGuided) {
                // Read only the reduction result after the existing completion fence.
                const auto* info=votes+4*w.tiles+4+128;
                const auto bits=info[2];
                uint16_t packedXY[2]={uint16_t(info[1]),uint16_t(info[1]>>16)};
                _Float16 xy[2];
                std::memcpy(xy,packedXY,sizeof(xy));
                direct->warpCamera.push_back({double(s.id),double(w.activeTriplet),double(bits&255),
                    double((bits>>8)&255),double((bits>>16)&255),double(bits>>24),double(xy[0]),
                    double(xy[1]),double(info[3]),double(info[0])});
            }
            if(trial.warpSupport) recordWarpSupport(s.id,votes,changed,pass);
            if(trial.fieldCompare) {
                const auto* compact=static_cast<const uint32_t*>(w.rawVotes.mapped);
                recordWarpSupport(s.id,compact,compact[w.tiles],compact[w.tiles+1]!=0,false,true);
            }
            if(trial.warpHierarchy) recordWarpSupport(s.id,votes,changed,pass,true);
            if(trial.warpPair) {
                const auto* raw=static_cast<const uint32_t*>(w.rawVotes.mapped);
                for(bool wide:{false,true})
                    recordWarpSupport(s.id,raw,raw[w.tiles],raw[w.tiles+1]!=0,wide,true);
                recordWarpPair(s.id,votes,false);
                recordWarpPair(s.id,raw,true);
            }
            // Keep the original top/bottom pair in 0/1. Markers 2..5
            // delimit guide, match, check and resolve, including stalls.
            auto span=[&](int i,int j){return double((ticks[j]-ticks[i])&w.mask)*w.tick;};
            const int route=!w.checkingMotion?0:verification.handle?3:pass?2:1;
            direct->warpStageTiming.push_back({double(s.id),double(w.reusedGuide),double(route),double(pass),
                span(0,2),span(2,3),span(3,4),span(4,5),span(5,1)});
        }
        if(w.motionRow!=SIZE_MAX) {
            auto& row=direct->warpSuitability[w.motionRow];
            row[4]=pass?1.:0.;
            // Exclude counterfactual skips from the observer's feedback loop.
            if(!trial.consensusMotion() && (row[3] || !trial.observesMotion())) {
                w.lowVotes=changed<12 && s.id<=w.voteOrdinal+12?std::min(2u,w.lowVotes+1):unsigned(changed<12);
                w.voteOrdinal=s.id;
            }
            w.motionRow=SIZE_MAX;
        }
        if(trial.warpPredict==6 && pass) w.quiet=0;
    }
    s.id=0;
    if(trial.warpQueue<2 || !valid) return;
    // A single preempted dispatch must not permanently suppress subsequent
    // attempts. Forget old pressure while backing off history attachment writes.
    const double wait=std::clamp(delay,0.,40.);
    const double now=steadyMs();
    // A top-of-pipe marker can run immediately and the rest of the work
    // still be delayed. Learn the entire submission-to-bottom interval.
    const double service=std::min(50.,wait+gpu);
    // After a long pause the old estimate no longer applies. Let the
    // first probe learn the new cost before reinstating a long cooldown.
    if(now-w.queueAt>300.) {
        w.serviceMs=w.costMs;
        w.pressure=0;
    }
    w.serviceMs+=(service>w.serviceMs?.65:.45)*(service-w.serviceMs);
    w.queueAt=now;
    // A sub-millisecond driver lead is already covered by the ordinary
    // margin. Keep the low-load cadence until a material delay appears.
    const bool overrun=service>w.budget && service>std::max(8.,1.25*w.period);
    w.congested=overrun || wait>1.5 || w.serviceMs>w.period+3.;
    if(overrun) {
        w.pressure=std::min(4u,w.pressure+1);
        if(w.pressure>=2) w.skip=std::max(w.skip,3u<<(w.pressure-2));
    } else if(w.pressure) --w.pressure;
}
void retireWarpTime() {
    auto& w=warp;
    if(!w.stamp.id || vkGetFenceStatus(dev,w.done)!=VK_SUCCESS) return;
    uint64_t ticks[6]{};
    if(vkGetQueryPoolResults(dev,w.timestamps,0,warpQueryCount(),sizeof(ticks),ticks,8,VK_QUERY_RESULT_64_BIT)==VK_SUCCESS)
        collectWarpTime(ticks);
}
// Reuse the already mapped FP16 perceptual proxy. Only call after the
// corresponding graphics fence (which also covers the compute lane).
// 16 x 16 proxy cells span roughly 120 x 133 pixels at the B384 setting.
// Keep local peaks so a small moving object can authorise the whole frame.
struct Activity {
    unsigned weak=0,medium=0,strong=0;
    unsigned spatial=0,temporal=0;
    bool aligned=false;
    bool quiet() const {return weak<24 || medium<12;}
};
// A 4 px/frame pan moves about one B384 cell over two intervals.
// Test a small set of displacements on the already deinterleaved green
// channel. Each candidate must improve on holding the same patch still.
static bool alignedPatch(const float16_t* a,const float16_t* c) {
    auto error=[&](int offset) {
        auto sad=vdupq_n_f16(0);
        for(int row=4;row<12;++row) {
            const int base=row*16+4;
            sad=vaddq_f16(sad,vabdq_f16(vld1q_f16(c+base),vld1q_f16(a+base+offset)));
        }
        return vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(sad)),vcvt_f32_f16(vget_high_f16(sad))));
    };
    const float still=error(0);
    if(still<.5f) return false;
    for(int offset:{1,-1,16,-16,15,-15,17,-17,2,-2,32,-32})
        if(error(offset)<std::min(3.2f,.65f*still)) return true;
    return false;
}
// Estimate four independent 4 x 6 patch vectors around a common corner.
// The two horizontal patches share one NEON load per row. A single 16 x 16
// block keeps a two-cell search border and needs no cross-tile reads.
static void motionAgreement(const float16_t* a,const float16_t* b,const float16_t* c,
                            float priorShare,Activity& score) {
    constexpr int offsets[]={1,-1,16,-16,15,-15,17,-17,2,-2,32,-32};
    auto sum=[](float16x4_t v){return vaddvq_f32(vcvt_f32_f16(v));};
    int vectors[4]{};
    bool consistent[4]{};
    for(int y=0;y<2;++y) {
        const int origin=16*(2+6*y)+4;
        auto cost=[&](int d) {
            auto sad=vdupq_n_f16(0);
            for(int j=origin;j<origin+96;j+=16)
                sad=vaddq_f16(sad,vabdq_f16(vld1q_f16(a+j+d),vld1q_f16(c+j)));
            return sad;
        };
        auto still=cost(0);
        float hold[]={sum(vget_low_f16(still)),sum(vget_high_f16(still))};
        if(hold[0]<.18f && hold[1]<.18f) continue;
        float best[]={hold[0],hold[1]},runner[]={1e6f,1e6f};
        int* d=vectors+2*y;
        for(int offset:offsets) {
            auto sad=cost(offset);
            float error[]={sum(vget_low_f16(sad)),sum(vget_high_f16(sad))};
            for(int i=0;i<2;++i) {
                if(error[i]<best[i]) {
                    runner[i]=best[i]; best[i]=error[i]; d[i]=offset;
                } else runner[i]=std::min(runner[i],error[i]);
            }
        }
        for(int i=0;i<2;++i) {
            if(hold[i]<.18f || best[i]>=std::min(1.2f,.7f*hold[i]) || runner[i]-best[i]<.025f) {
                d[i]=0;
                continue;
            }
            // Distribute the endpoint vector around B according to the
            // source timestamps. Each warped interval must beat holding.
            auto agrees=[&](const float16_t* input,int shift,float share) {
                const bool two=std::abs(shift)==2 || std::abs(shift)==32;
                const int step=two?shift/2:shift;
                const float distance=share*(two?2.f:1.f);
                const int base=distance>=1.f?step:0;
                const auto weight=vdup_n_f16(distance-(base?1.f:0.f));
                auto moving=vdup_n_f16(0),stationary=moving;
                for(int j=origin+4*i;j<origin+96;j+=16) {
                    const auto mid=vld1_f16(b+j);
                    const auto p=vld1_f16(input+j+base);
                    const auto q=vld1_f16(input+j+base+step);
                    auto aligned=vfma_f16(p,vsub_f16(q,p),weight);
                    moving=vadd_f16(moving,vabd_f16(mid,aligned));
                    stationary=vadd_f16(stationary,vabd_f16(mid,vld1_f16(input+j)));
                }
                return sum(moving)<.92f*sum(stationary);
            };
            consistent[2*y+i]=agrees(a,d[i],priorShare) && agrees(c,-d[i],1.f-priorShare);
        }
    }
    for(int i=0;i<4;++i) if(vectors[i]) {
        unsigned neighbors=0,verified=0;
        for(int j=0;j<4;++j) if(vectors[i]==vectors[j]) {
            ++neighbors;
            verified+=consistent[j];
        }
        score.spatial=std::max(score.spatial,neighbors);
        score.temporal=std::max(score.temporal,verified);
    }
}
bool compactActivity(bool previousPair,Activity& score) const {
    const int last=previousPair?(index+2)%3:index;
    const auto& c=slots[last];
    const auto& b=slots[(last+2)%3];
    const auto& a=slots[(last+1)%3];
    auto matches=[&](const Slot& other,uint64_t ordinal) {
        return other.warpOrdinal==ordinal && other.data[3].mapped &&
            other.warpStride==c.warpStride && other.warpOffset==c.warpOffset &&
            other.warpWidth==c.warpWidth && other.warpHeight==c.warpHeight;
    };
    if(presentId<(previousPair?2u:3u) || !matches(c,presentId) || !matches(b,presentId-1) ||
       (!previousPair && !matches(a,presentId-2)) || c.warpWidth<16 || c.warpWidth%8 ||
       c.warpHeight<16 || c.warpWidth>960 || c.warpHeight>540) return false;
    auto data=[&](const Slot& slot){
        return static_cast<const float16_t*>(slot.data[3].mapped)+4*c.warpOffset;
    };
    auto* newest=data(c);
    auto* middle=data(b);
    auto* oldest=previousPair?nullptr:data(a);
    auto delta=[](const float16x8x4_t& x,const float16x8x4_t& y) {
        return vmaxq_f16(vabdq_f16(x.val[0],y.val[0]),vmaxq_f16(
            vabdq_f16(x.val[1],y.val[1]),vabdq_f16(x.val[2],y.val[2])));
    };
    const bool consensus=trial.consensusMotion();
    const float priorShare=oldest?float(warp.prior/(warp.prior+warp.interval)):.5f;
    alignas(16) float16_t before[256],center[256],after[256];
    for(int y=0;y<c.warpHeight;y+=16) for(int x=0;x<c.warpWidth;x+=16) {
        auto weak=vdupq_n_u16(0),medium=weak,strong=weak;
        for(int j=y;j<std::min(y+16,c.warpHeight);++j)
            for(int i=x;i<std::min(x+16,c.warpWidth);i+=8) {
                const int p=4*(j*c.warpStride+i);
                auto mid=vld4q_f16(middle+p);
                auto end=vld4q_f16(newest+p);
                auto d=delta(end,mid);
                if(oldest) {
                    auto begin=vld4q_f16(oldest+p);
                    d=vminq_f16(d,delta(mid,begin));
                    const int dest=(j-y)*16+i-x;
                    vst1q_f16(before+dest,begin.val[1]);
                    if(consensus) vst1q_f16(center+dest,mid.val[1]);
                    vst1q_f16(after+dest,end.val[1]);
                }
                // True masks are -1. Subtract to accumulate population.
                weak=vsubq_u16(weak,vcgeq_f16(d,vdupq_n_f16(.004f)));
                medium=vsubq_u16(medium,vcgeq_f16(d,vdupq_n_f16(.012f)));
                strong=vsubq_u16(strong,vcgeq_f16(d,vdupq_n_f16(.030f)));
            }
        score.weak=std::max(score.weak,unsigned(vaddvq_u16(weak)));
        score.medium=std::max(score.medium,unsigned(vaddvq_u16(medium)));
        score.strong=std::max(score.strong,unsigned(vaddvq_u16(strong)));
        if(previousPair && score.weak>=24) return true;
        if(oldest && vaddvq_u16(medium)>=12 && x+16<=c.warpWidth &&
           y+16<=c.warpHeight) {
            if(consensus) {
                motionAgreement(before,center,after,priorShare,score);
                // Observation measures the peak for calibration. Live admission
                // needs only a pair and stops scanning as soon as it finds one.
                if(score.temporal>=(trial.observesMotion()?4u:2u)) return true;
            } else if(alignedPatch(before,after)) {
                score.aligned=true;
                return true;
            }
        }
    }
    return true;
}
bool admitWarpMotion(const Activity& score,bool known,double start) {
    auto& w=warp;
    if(!known || direct->warpSuitability.size()>=90000) {
        ++direct->warpUnknown;
        return true;
    }
    // Preserve a pair even following low GPU support. A tiny moving
    // object may cover just two of the four proxy patches.
    const bool quiet=score.quiet();
    const bool recentFailures=w.lowVotes>=2 && direct->frames<=w.voteOrdinal+12;
    bool likely=trial.consensusMotion()?score.temporal>=2:
        score.aligned || (!quiet && !recentFailures);
    if(likely) w.motionSkips=0;
    else if(++w.motionSkips>=(quiet?8u:trial.consensusMotion()?3u:2u)) {
        w.motionSkips=0;
        likely=true;
        if(!trial.observesMotion()) ++direct->warpProbes;
    }
    const bool admit=likely || trial.observesMotion();
    if(!admit && quiet && (trial.warpPredict==3 || trial.warpPredict==6)) {
        w.idleInputs=5;
        if(trial.warpPredict==6) w.quiet=0;
    } else if(!admit && trial.warpPredict==6 && !w.supported && ++w.quiet>=3) {
        // A veto bypasses the GPU's low-support cooldown. Bound the pause
        // for changing content to two real draws and require a fresh triple.
        w.motionCooldown=2;
        w.quiet=0;
    }
    if(admit) w.motionRow=direct->warpSuitability.size();
    direct->warpSuitability.push_back({double(score.weak),double(score.medium),
        double(score.strong),likely?1.:0.,admit?-2.:-1.,(steadyMs()-start)*1000.,
        double(score.spatial),double(score.temporal)});
    return admit;
}
bool wantHistory() {
    auto& w=warp;
    retireWarpTime();
    if(trial.warpPredict) {
        auto& s=slots[index];
        s.warpOrdinal=presentId+1;
        s.warpStride=std::max(params.firstW,params.gridW);
        s.warpOffset=s.warpStride*params.firstH;
        s.warpWidth=params.gridW;
        s.warpHeight=params.gridH;
    }
    w.prior=w.interval;
    w.interval=w.last>0?sourceTime-w.last:0;
    w.last=sourceTime;
    // Check cadence and backpressure before enabling history writes.
    w.arrivalGap=w.arrival-w.lastArrival;
    w.lastArrival=w.arrival;
    if(!w.clockAt || w.arrival-w.clockAt>=250) {
        double remaining=0;
        if(!warpClock || !warpClock(w.period,remaining)) w.period=0;
        w.clockAt=w.arrival;
    }
    const bool variable=trial.variableWarp;
    auto& g=direct->warpGates;
    uint64_t* reject=nullptr;
    if(!(w.period>=4 && w.period<=21)) reject=&g.clock;
    else if(!(w.interval>=1.85*w.period && w.interval<=(variable?65.:52.))) reject=&g.cadence;
    // Allow a quarter millisecond of timestamp noise at the 2:1 boundary.
    // The guide lookup itself stays inside the validated search envelope.
    else if(variable ? w.valid && std::max(w.prior,w.interval)>2*std::min(w.prior,w.interval)+.25
                     : std::abs(w.prior-w.interval)>.18*w.interval) reject=&g.jitter;
    else if(std::abs(w.arrivalGap-w.interval)>(variable?std::max(2*w.period,.6*w.interval):
                                                         std::max(4.,.3*w.interval))) reject=&g.arrival;
    else if(steadyMs()-w.arrival>=w.interval*(variable?.6:.35)) reject=&g.delay;
    else if(!previousDraw) reject=&g.fence;
    else {
        const auto r=vkGetFenceStatus(dev,previousDraw);
        if(r==VK_NOT_READY) reject=&g.fence;
        else check(r,"history fence");
    }
    w.steady=reject?0:std::min(4u,w.steady+1);
    if(!reject && !variable && w.steady<3) reject=&g.warm;
    if(w.skip) {
        --w.skip;
        if(!reject) reject=&g.cooldown;
    }
    if(w.motionCooldown) {
        --w.motionCooldown;
        if(!reject) reject=&direct->warpMotionCooldown;
    }
    if(w.idleInputs) {
        --w.idleInputs;
        if(!reject) {
            Activity recent;
            const auto start=steadyMs();
            const bool idle=compactActivity(true,recent) && recent.weak<24;
            direct->warpHistoryUs+=(steadyMs()-start)*1000.;
            if(idle) reject=&direct->warpIdleHistory;
            else w.idleInputs=0;
        }
    }
    if(reject) {
        ++*reject;
        w.valid=0;
        ++direct->warpSkipped;
        return false;
    }
    return true;
}
// Consume the acquired original while the real draw still owns the WGC
// lease. The guide and HDR ring only advance together in commitHistory.
void captureWarpGuide(VkCommandBuffer cmd) {
    auto& w=warp;
    warpBarrier(cmd,w.guide.image,w.guideResident?warpGeneral:VK_IMAGE_LAYOUT_UNDEFINED,warpGeneral,
                warpCompute,warpRead|warpWrite,warpCompute,warpWrite);
    w.guideResident=true;
    w.enhanced[w.head]=params.action!=0;
    const int pc[]={int(width),int(height),params.left,params.top,int(w.head)};
    vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(pc),pc);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,w.captureGuide);
    vkCmdDispatch(cmd,(w.x+7)/8,(w.y+7)/8,1);
    w.seedPrepared=false;
    if(trial.warpField && w.valid>=2) {
        ++direct->fieldChances;
        // Precompute only on sustained demand with at least a refresh to
        // spare. A miss moves the same search into the prediction dispatch.
        const unsigned recent=w.fieldDemand;
        w.fieldDemand=(recent<<1)&7u;
        const bool likely=(recent&(recent-1u))!=0 && w.interval-(steadyMs()-w.arrival)>w.period+w.costMs;
        w.seedPrepared=!trial.fieldLazy && (!trial.fieldSmart || likely);
    } else w.fieldDemand=0;
    if(w.seedPrepared) {
        // Prepare the regional search while this original is still bound.
        // The queue orders these stores after all older prediction reads.
        warpBarrier(cmd,w.guide.image,warpGeneral,warpGeneral,warpCompute,warpWrite,warpCompute,warpRead);
        warpBarrier(cmd,w.flow.image,w.seedResident?warpGeneral:VK_IMAGE_LAYOUT_UNDEFINED,warpGeneral,
                    warpCompute,warpRead|warpWrite,warpCompute,warpWrite);
        w.seedResident=true;
        WarpParams seed{int(width),int(height),2,0.f,0,int((w.head+1)%3),
                        float(std::clamp(w.prior/w.interval,.5,2.)),0};
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,w.layout,0,1,&w.seedSet,0,nullptr);
        vkCmdPushConstants(cmd,w.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(seed),&seed);
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,w.coarse);
        vkCmdDispatch(cmd,(width+1023)/1024,(height+1023)/1024,1);
        ++direct->captureFields;
    }
    vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(Frame),&params);
    ++direct->captureGuides;
}
void commitHistory() {
    warp.head=(warp.head+1)%3;
    warp.valid=std::min(3u,warp.valid+1);
}
void finishHistoryTarget(VkCommandBuffer cmd) {
    if(trial.warpPair)
        warpBarrier(cmd,warp.original[warp.head].image,outputLayout,warpGeneral,writer,outputAccess,warpCompute,warpRead);
    auto image=warp.real[warp.head].image;
    if(checkingHistory) {
        // Diagnostic only. Compare both FP16 attachments after the real frame fence.
        warpBarrier(cmd,image,outputLayout,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    writer,outputAccess,warpTransfer,VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.bufferOffset=VkDeviceSize(width)*height*8;
        copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        copy.imageExtent={width,height,1};
        vkCmdCopyImageToBuffer(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,verification.handle,1,&copy);
        warpBarrier(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,warpGeneral,
                    writer|warpTransfer,outputAccess|VK_ACCESS_TRANSFER_READ_BIT,warpCompute,warpRead);
    } else {
        warpBarrier(cmd,image,outputLayout,warpGeneral,writer,outputAccess,warpCompute,warpRead);
    }
    commitHistory();
    ++direct->historyDraws;
}
void saveReal(VkCommandBuffer cmd,VkImage src) {
    auto& w=warp;
    auto dst=w.real[w.head].image;
    warpBarrier(cmd,dst,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                warpCompute,0,warpTransfer,VK_ACCESS_TRANSFER_WRITE_BIT);
    warpCopy(cmd,src,dst);
    warpBarrier(cmd,dst,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,warpGeneral,
                warpTransfer,VK_ACCESS_TRANSFER_WRITE_BIT,warpCompute,warpRead);
    commitHistory();
    ++direct->warpCopies;
}

void warpBegin() {
    check(vkResetCommandBuffer(warp.cmd,0),"warp reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(warp.cmd,&bi),"warp begin");
}
void calibrateWarp(Sample& s) {
    VkCalibratedTimestampInfoKHR domains[]={
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_DEVICE_KHR},
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR}};
    uint64_t ticks[2]{};
    check(calibrate(dev,2,domains,ticks,&s.deviation),"warp clock calibration");
    s.device=ticks[0]; s.cpu=ticks[1];
}
// Only after the real rendering fence. Reuse the resolve query pair and
// move the upcoming prediction's calibration forward, without setting its
// in-flight id until the command is actually submitted.
std::array<double,7> scoreRealDraw(double limit) {
    auto& w=warp;
    uint64_t ticks[2]{};
    const int slot=previousDrawSlot;
    const bool got=slot>=0 && slots[slot].fence==previousDraw &&
        vkGetQueryPoolResults(dev,queryPool,slot*4+2,2,sizeof(ticks),ticks,8,VK_QUERY_RESULT_64_BIT)==VK_SUCCESS;
    auto& s=w.stamp;
    calibrateWarp(s);
    const double slack=limit-(steadyMs()-w.arrival);
    const double id=double(direct->frames);
    const std::array<double,7> unknown{id,-1.,-1.,-1.,slack,0.,-1.};
    if(!got || s.deviation>=250000) return unknown;
    // Both GPU timestamps precede the calibration. Subtract backwards
    // modulo the graphics queue timestamp width, including across wrap.
    const double end=double(s.cpu)*qpcMs-double((s.device-ticks[1])&drawMask)*tickMs;
    const double span=double((ticks[1]-ticks[0])&drawMask)*tickMs;
    const double wait=end-span-samples[slot].resolve;
    const double tail=submitTime()-end;
    const double error=double(s.deviation)*1e-6+.01;
    if(!(span>0 && wait>=-error && tail>=-error && wait+span+tail<2000.)) return unknown;
    const double queueMs=std::max(0.,wait);
    // Long pre-dispatch waits can be followed by an empty queue. Look
    // instead for a stretched draw relative to recent clean execution.
    // Forget stale evidence and allow at least every second candidate.
    const double now=steadyMs();
    if(now-w.drawAt>750. || !w.drawFloor) {
        w.drawFloor=span;
        w.drawSkipped=false;
    }
    const double excess=span-w.drawFloor;
    const bool stretched=span>2.5*w.drawFloor && excess>.5*w.period;
    w.drawFloor=std::min(span,w.drawFloor*1.04);
    w.drawAt=now;
    double prediction=std::clamp(w.costMs,1.,7.)+.5;
    if(!w.drawSkipped) {
        if(stretched) prediction+=2.*excess;
        // A full refresh spent before the draw plus a narrow remaining
        // window can strand even an otherwise short prediction.
        if(trial.warpDraw>=3 && queueMs>w.period+error)
            prediction=std::max(prediction,1.25*w.period);
    }
    return {id,queueMs,span,std::max(0.,tail),slack,prediction,prediction>slack?1.:0.};
}
void warpSubmit(VkSemaphore signal={}) {
    auto& w=warp;
    check(vkEndCommandBuffer(w.cmd),"warp end");
    check(vkResetFences(dev,1,&w.done),"warp reset fence");
    VkPipelineStageFlags stage=warpTransfer;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,signal?1u:0u,&w.available,&stage,
                    1,&w.cmd,signal?1u:0u,&signal};
    if(!signal && trial.warpQueue) {
        auto& s=w.stamp;
        if(!trial.warpDraw) calibrateWarp(s);
        s.id=direct->frames;
        w.outcome=0;
        w.budget-=steadyMs()-w.arrival;
        s.proxy=submitTime();
    }
    check(vkQueueSubmit(queue,1,&si,w.done),"warp submit");
}
void computeWarp(float lead) {
    auto& w=warp;
    warpBegin();
    vkCmdResetQueryPool(w.cmd,w.timestamps,0,warpQueryCount());
    auto mark=[&](uint32_t slot){
        if(trial.warpStages) vkCmdWriteTimestamp(w.cmd,warpCompute,w.timestamps,slot);
    };
    vkCmdWriteTimestamp(w.cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,w.timestamps,0);
    const bool reuse=w.initialized && w.lastComputed+1==presentId;
    w.reusedGuide=trial.warpCapture || reuse;
    WarpParams pc{int(width),int(height),2,lead,int(reuse),int(w.head),
                  trial.variableWarp?float(std::clamp(w.prior/w.interval,.5,2.)):1.f,trial.warpTestDx};
    vkCmdPushConstants(w.cmd,w.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(pc),&pc);
    auto dispatch=[&](VkPipeline pipe,uint32_t x,uint32_t y) {
        vkCmdBindPipeline(w.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipe);
        vkCmdDispatch(w.cmd,(x+7)/8,(y+7)/8,1);
    };
    warpBarrier(w.cmd,w.predicted.image,w.initialized?warpGeneral:VK_IMAGE_LAYOUT_UNDEFINED,warpGeneral,
                warpCompute|warpTransfer,warpWrite|warpRead|VK_ACCESS_TRANSFER_READ_BIT,warpCompute,warpWrite|warpRead);
    auto match=[&](VkDescriptorSet set,SharedImage* frames,SharedImage& guide,SharedImage& flow,Buffer& votes,bool raw) {
        VkDescriptorImageInfo ii[7]{};
        VkDescriptorBufferInfo bi{votes.handle,0,VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[9]{};
        for(uint32_t i=0;i<7;i++) {
            auto& surface=i<3?frames[(w.head+i)%3]:i<5?guide:i==5?flow:w.predicted;
            VkSampler sampler=i<3?w.linear:i==4?w.match:VK_NULL_HANDLE;
            ii[i]={sampler,surface.view,warpGeneral};
            writes[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,set,i,0,1,sampler?
              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&ii[i]};
        }
        writes[7]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,set,7,0,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,nullptr,&bi};
        // Keep the matcher, compact shadow and verification oracle linear.
        VkDescriptorImageInfo projection=ii[2];
        if(w.cubic && !raw) projection.sampler=w.cubic;
        writes[8]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,set,8,0,1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&projection};
        vkUpdateDescriptorSets(dev,trial.warpField?9u:8u,writes,0,nullptr);
        for(auto* img:{&guide,&flow}) {
            if(trial.warpCapture && img==&guide) continue;
            warpBarrier(w.cmd,img->image,(w.initialized || (!raw && w.seedResident))?warpGeneral:VK_IMAGE_LAYOUT_UNDEFINED,warpGeneral,
                        warpCompute|warpTransfer,warpWrite|warpRead|VK_ACCESS_TRANSFER_READ_BIT,warpCompute,warpWrite|warpRead);
        }
        vkCmdBindDescriptorSets(w.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,w.layout,0,1,&set,0,nullptr);
        if(!trial.warpCapture) dispatch(w.luma,w.x,w.y);
        if(!raw) mark(2);
        warpBarrier(w.cmd,guide.image,warpGeneral,warpGeneral,warpCompute,warpWrite,warpCompute,warpRead);
        if(trial.warpPair || trial.warpGuided) dispatch(w.camera,16,8);
        if(trial.warpGuided) {
            // Anchor search, global vote and local refinement all stay on
            // this queue. No CPU readback or new queue wait on the path.
            w.activeTriplet=w.enhanced[0]+w.enhanced[1]+w.enhanced[2];
            VkMemoryBarrier edge{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,warpWrite,warpRead};
            vkCmdPipelineBarrier(w.cmd,warpCompute,warpCompute,0,1,&edge,0,nullptr,0,nullptr);
            dispatch(w.reduceCamera,8,8);
            vkCmdPipelineBarrier(w.cmd,warpCompute,warpCompute,0,1,&edge,0,nullptr,0,nullptr);
        }
        if(trial.warpField && !raw) {
            w.fieldDemand|=1u;
            if(!w.seedPrepared) {
                // Same ordered triplet as capture. Binding 5 has a reserved
                // seed strip, disjoint from the subsequent fine field.
                dispatch(w.coarse,(width+127)/128,(height+127)/128);
                warpBarrier(w.cmd,flow.image,warpGeneral,warpGeneral,warpCompute,warpWrite,warpCompute,warpRead|warpWrite);
                ++direct->fieldDeferred;
            }
        }
        dispatch(raw && trial.fieldCompare?w.compactSearch:w.search,(w.x+7)/8,(w.y+7)/8);
        if(trial.warpHierarchy) {
            // Independent writes to the upper-left and bottom guide fields.
            dispatch(w.coarse,(w.x+15)/16,(w.y+15)/16);
            warpBarrier(w.cmd,flow.image,warpGeneral,warpGeneral,warpCompute,warpWrite,warpCompute,warpRead|warpWrite);
            dispatch(w.recenter,(w.x+7)/8,(w.y+7)/8);
        }
        if(!raw) mark(3);
        warpBarrier(w.cmd,flow.image,warpGeneral,warpGeneral,warpCompute,warpWrite,warpCompute,warpRead);
        // The shadow shader writes only its own diagnostic range. It cannot
        // enable indirect execution, update motion feedback or write output.
        if(trial.warpHierarchy) dispatch(w.wideAudit,(width+15)/16,(height+15)/16);
        if(raw) {
            // Always score the original. Its indirect arguments are never consumed.
            auto* args=static_cast<uint32_t*>(votes.mapped)+w.tiles;
            args[0]=args[1]=0; args[2]=(height+7)/8; args[3]=1;
            dispatch(trial.fieldCompare?w.compactCheck:w.precheck,(width+15)/16,(height+15)/16);
        }
    };
    if(trial.warpPair) {
        w.activeTriplet=w.enhanced[0]+w.enhanced[1]+w.enhanced[2];
        match(w.rawSet,w.original,w.rawGuide,w.rawFlow,w.rawVotes,true);
    }
    if(trial.fieldCompare) match(w.rawSet,w.real,w.guide,w.rawFlow,w.rawVotes,true);
    match(w.set,w.real,w.guide,w.flow,w.votes,false);
    // Bypass the extra pass during sustained motion. Only completed
    // decisions update this state. Interrupted jobs keep their own route.
    w.checkingMotion=w.precheck && (verification.handle || w.supported<2);
    if(w.checkingMotion) {
        // The single slot fence protects reuse of this coherent mapped tail.
        // Shader workgroups can only enable the dispatch, never cancel it.
        auto* args=static_cast<uint32_t*>(w.votes.mapped)+w.tiles;
        args[0]=0; args[1]=0; args[2]=(height+7)/8; args[3]=1;
        dispatch(w.precheck,(width+15)/16,(height+15)/16);
        mark(4);
        VkMemoryBarrier gate{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,warpWrite,
                             VK_ACCESS_INDIRECT_COMMAND_READ_BIT|warpWrite};
        vkCmdPipelineBarrier(w.cmd,warpCompute,VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT|warpCompute,
                             0,1,&gate,0,nullptr,0,nullptr);
        // Verification always runs the full shader as an independent oracle.
        if(verification.handle) dispatch(w.resolve,width,height);
        else {
            vkCmdBindPipeline(w.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,w.approved);
            vkCmdDispatchIndirect(w.cmd,w.votes.handle,(w.tiles+1)*sizeof(uint32_t));
        }
    } else {
        mark(4); // No precheck on the direct path.
        dispatch(w.resolve,width,height);
    }
    mark(5);
    VkMemoryBarrier readback{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,warpWrite,VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(w.cmd,warpCompute,VK_PIPELINE_STAGE_HOST_BIT,0,1,&readback,0,nullptr,0,nullptr);
    vkCmdWriteTimestamp(w.cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,w.timestamps,1);
    warpSubmit();
    w.initialized=true;
    w.lastComputed=presentId;
    ++direct->warpStarts;
}
void showWarp(uint32_t i,std::array<double,6>& row) {
    auto& w=warp;
    auto& o=outputs.at(i);
    warpBegin();
    warpBarrier(w.cmd,w.predicted.image,warpGeneral,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                warpCompute,warpWrite,warpTransfer,VK_ACCESS_TRANSFER_READ_BIT);
    warpBarrier(w.cmd,o.image,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                warpTransfer,0,warpTransfer,VK_ACCESS_TRANSFER_WRITE_BIT);
    warpCopy(w.cmd,w.predicted.image,o.image);
    warpBarrier(w.cmd,w.predicted.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,warpGeneral,
                warpTransfer,VK_ACCESS_TRANSFER_READ_BIT,warpCompute,warpWrite);
    warpBarrier(w.cmd,o.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                warpTransfer,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0);
    warpSubmit(o.ready);
    ++displayId;
    VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR,nullptr,1,&displayId};
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,&id,1,&o.ready,1,&chain,&i};
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    row[4]=double(qpc.QuadPart);
    auto status=vkQueuePresentKHR(queue,&pi);
    QueryPerformanceCounter(&qpc);
    row[5]=double(qpc.QuadPart);
    if(status!=VK_SUBOPTIMAL_KHR && status!=VK_ERROR_OUT_OF_DATE_KHR) check(status,"warp present");
}
// Small moving objects can pass the same per-tile confidence checks as
// a full pan. Ignore isolated changes scattered across a static screen.
bool localSupport(const uint32_t* votes) const {
    const unsigned cols=(width+15)/16,rows=(height+15)/16;
    for(unsigned y=0;y<rows;y+=8) for(unsigned x=0;x<cols;x+=8) {
        unsigned count=0;
        for(unsigned j=y;j<std::min(y+8,rows);++j)
            for(unsigned i=x;i<std::min(x+8,cols);++i) count+=votes[j*cols+i]&1u;
        if(count>=12) return true;
    }
    return false;
}
// A single pre-recorded bottom timestamp travels through the real graphics
// queue. Never recycle its fence or query while a previous marker is pending.
bool retireWarpProbe() {
    auto& w=warp;
    if(w.probeRow==SIZE_MAX) return true;
    const auto state=vkGetFenceStatus(dev,w.probeDone);
    if(state==VK_NOT_READY) return false;
    check(state,"Framewarp marker fence");
    uint64_t tick{};
    check(vkGetQueryPoolResults(dev,w.probePool,0,1,sizeof(tick),&tick,8,VK_QUERY_RESULT_64_BIT),
          "Framewarp marker time");
    const auto& s=w.probeStamp;
    const double error=double(s.deviation)*1e-6;
    const double ms=double(s.cpu)*qpcMs+double((tick-s.device)&w.mask)*w.tick-s.proxy;
    auto& row=direct->warpQueueProbes[w.probeRow];
    row[4]=error<.25 && ms>=-error-.01 && ms<=submitTime()-s.proxy+error+.01?
           std::max(0.,ms):-1.;
    w.probeRow=SIZE_MAX;
    return true;
}
void submitWarpProbe(double spare) {
    auto& w=warp;
    VkCalibratedTimestampInfoKHR domains[]={
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_DEVICE_KHR},
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR}};
    auto& s=w.probeStamp;
    uint64_t ticks[2]{};
    check(vkResetFences(dev,1,&w.probeDone),"Framewarp marker reset");
    check(calibrate(dev,2,domains,ticks,&s.deviation),"Framewarp marker calibration");
    s.device=ticks[0]; s.cpu=ticks[1];
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,0,nullptr,nullptr,1,&w.probeCmd};
    s.proxy=submitTime();
    check(vkQueueSubmit(queue,1,&submit,w.probeDone),"Framewarp marker submit");
    w.probeRow=direct->warpQueueProbes.size();
    direct->warpQueueProbes.push_back({double(direct->frames),spare,(submitTime()-s.proxy)*1000.,0.,-2.,0.});
}
bool warpIdle(HANDLE source,const std::function<bool()>& active) override {
    auto& w=warp;
    if(w.valid<3 || w.attempt==presentId || !active()) return false;
    w.attempt=presentId;
    // WGC timestamps are useful for deltas but may be ahead of callback QPC.
    // Budget from our own pickup, never subtract across those clock domains.
    auto age=[&] {return steadyMs()-w.arrival;};
    auto& g=direct->warpGates;
    const bool variable=trial.variableWarp;
    retireWarpTime();
    const bool adaptive=trial.warpQueue>=2;
    const double base=variable?std::clamp(w.costMs+1.,2.,8.):3.;
    // Decay toward a cheap probe when a burst subsides, even without new
    // completions. Never extend the expected real frame deadline.
    const double extra=adaptive && w.congested?std::max(0.,w.serviceMs+1.5-base)*
        std::clamp((300.-(steadyMs()-w.queueAt))/200.,0.,1.):0.;
    const double reserve=base+extra;
    double limit=w.interval-std::max(3.,std::min(w.interval*.2,w.period*.6));
    auto pressure=[&] {
        if(adaptive && age()+base<=limit && age()+reserve>limit) ++direct->warpPressure;
    };
    if(age()<0 || age()+reserve>limit) {
        pressure();++g.deadline;++direct->warpLate;w.skip=variable?1:3;return false;
    }
    auto ready=[&](VkFence f){
        auto r=vkGetFenceStatus(dev,f);
        if(r==VK_NOT_READY) return false;
        check(r,"warp fence");
        return true;
    };
    auto interrupted=[&](DWORD ms){
        auto r=WaitForSingleObject(source,ms);
        if(r==WAIT_FAILED) throw std::runtime_error("warp source wait");
        if(r==WAIT_OBJECT_0) ++direct->warpSource;
        return r==WAIT_OBJECT_0;
    };
    if(!ready(w.done)){++g.warping;++direct->warpBusy;w.skip=variable?1:4;return false;}
    // The fence can have signaled between the first poll and ready().
    retireWarpTime();
    if(w.stamp.id) {++g.warping;++direct->warpBusy;return false;}
    const bool early=trial.warpProbe>=4;
    const bool observe=trial.warpProbe==1 || trial.warpProbe==5;
    bool probing=false;
    auto beginProbe=[&] {
        if(!retireWarpProbe()) {
            ++direct->warpProbeBusy;
            return observe;
        }
        if((trial.warpProbe==3 && (!w.congested || steadyMs()-w.queueAt>300.)) ||
           direct->warpQueueProbes.size()>=90000) {
            ++direct->warpProbeBypass;
            return true;
        }
        submitWarpProbe(limit-age()-reserve);
        probing=true;
        return true;
    };
    auto decide=[&](int outcome) {
        if(!probing) return;
        auto& row=direct->warpQueueProbes[w.probeRow];
        row[3]=submitTime()-w.probeStamp.proxy;
        row[5]=outcome;
    };
    // Put the early marker behind the real present before waiting for its
    // rendering fence. It uses a separate command buffer with no image access.
    if(early && !beginProbe()) return false;
    // Wake immediately for WGC throughout the optional work. The observer
    // remains responsible for Hexagon pickup. No graphics fence waits here.
    while(!ready(previousDraw)){
        if(age()+reserve>limit || !active()) {
            decide(4);pressure();++g.drawWait;
            ++direct->warpBusy;
            // A short interval can miss while the next, longer one fits.
            if(!variable || ++w.drawMisses>=2) {w.skip=variable?1:4;w.drawMisses=0;}
            return false;
        }
        if(interrupted(1)) {decide(3);return true;}
    }
    if(interrupted(0)) {decide(3);return true;}
    if(!active()) {decide(4);return false;}
    w.drawMisses=0;
    float lead=.5f;
    double target=w.interval*.5;
    if(variable) {
        // The next tick may still belong to the real present. Pick the
        // earliest feasible refresh and never queue behind that present.
        double period=0,remaining=0;
        if(!warpClock || !warpClock(period,remaining) || !(period>=4 && period<=21 &&
           remaining>=0 && remaining<=period && std::abs(period-w.period)<.2)) {
            decide(4);++g.deadline;++direct->warpLate;return false;
        }
        const double now=age();
        target=now+remaining;
        const double earliest=now+reserve+1.;
        while(target<now+base+1.) target+=period;
        const double ordinary=target;
        while(target<earliest) target+=period;
        if(target>limit+1. || target<=0) {
            if(ordinary<=limit+1.) ++direct->warpPressure;
            decide(4);++g.deadline;++direct->warpLate;return false;
        }
        if(target>ordinary) ++direct->warpDeferred;
        lead=float(target/w.interval);
        limit=std::min(limit,target+.25*period);
    }
    if(trial.warpPredict) {
        if(trial.warpProbe && !early && !beginProbe()) return false;
        Activity score;
        const auto start=steadyMs();
        const bool known=compactActivity(false,score);
        if(interrupted(0)) {decide(3);return true;}
        if(!active() || age()+reserve>limit) {decide(4);++g.deadline;++direct->warpLate;return false;}
        const auto previousProbes=direct->warpProbes;
        if(!admitWarpMotion(score,known,start)) {decide(5);return false;}
        if(probing || trial.warpDraw) {
            auto cancel=[&](int outcome) {
                // A CPU-approved candidate canceled before dispatch has
                // neither a motion veto nor a GPU verdict.
                decide(outcome);
                if(w.motionRow!=SIZE_MAX) {
                    direct->warpSuitability[w.motionRow][4]=-3.;
                    w.motionRow=SIZE_MAX;
                } else --direct->warpUnknown;
                direct->warpProbes=previousProbes;
            };
            if(trial.warpDraw) {
                auto row=scoreRealDraw(limit);
                if(interrupted(0)) row[6]=3.;
                else if(!active() || age()+reserve>limit) row[6]=4.;
                else {
                    w.drawSkipped=row[6]==1.;
                    if((trial.warpDraw==2 || trial.warpDraw==4) && w.drawSkipped) row[6]=2.;
                }
                if(direct->warpDraws.size()<90000) direct->warpDraws.push_back(row);
                if(row[6]>=2.) {
                    cancel(int(row[6]));
                    if(row[6]==4.) {++g.deadline;++direct->warpLate;}
                    return row[6]==3.;
                }
            } else {
                // At most one interruptible WGC wait. Keep the original deadline
                // and never poll in a loop or wait for the marker on the CPU.
                if(!ready(w.probeDone) && limit-age()-reserve>1.5 && interrupted(1)) {
                    cancel(3);return true;
                }
                const bool clear=ready(w.probeDone);
                if(interrupted(0)) {cancel(3);return true;}
                if(!active() || age()+reserve>limit) {
                    cancel(4);++g.deadline;++direct->warpLate;return false;
                }
                if(!clear && !observe) {
                    cancel(2);
                    return false;
                }
                decide(clear?0:1);
            }
        }
    }
    const double due=target-1.;
    if(direct->warpPlan.size()<90000)
        direct->warpPlan.push_back({w.interval,w.prior,w.arrivalGap,lead,target});
    w.budget=limit; // converted to remaining milliseconds just before submission
    w.reserved=reserve;
    computeWarp(lead);
    while(!ready(w.done)){
        if(age()>limit || !active()) {w.outcome=1;++g.warping;++direct->warpLate;return false;}
        if(interrupted(1)) {w.outcome=2;return true;}
    }
    uint64_t ticks[6]{};
    check(vkGetQueryPoolResults(dev,w.timestamps,0,warpQueryCount(),sizeof(ticks),ticks,8,VK_QUERY_RESULT_64_BIT),"warp GPU time");
    collectWarpTime(ticks);
    const auto* votes=static_cast<const uint32_t*>(w.votes.mapped);
    uint32_t moved=0;
    if(w.checkingMotion && !verification.handle) moved=votes[w.tiles];
    else for(uint32_t j=0;j<w.tiles;++j) moved+=votes[j]&1u;
    if(verification.handle) for(uint32_t j=0;j<w.tiles;++j) {
        direct->warpSamples+=(votes[j]>>1)&1;
        direct->warpHeldError+=(votes[j]>>2)&32767;
        direct->warpPredError+=votes[j]>>17;
        if(trial.fieldCompare) {
            const auto compact=static_cast<const uint32_t*>(w.rawVotes.mapped)[j];
            if(((compact^votes[j])&0x1fffeu)!=0)
                throw std::runtime_error("Paired predictions sampled different reference pixels");
            direct->compactPanError+=compact>>17;
        }
    }
    double coverage=double(moved)/w.tiles;
    if(direct->predictions.size()>=90000) return false;
    direct->predictions.push_back({double(direct->frames),double((ticks[1]-ticks[0])&w.mask)*w.tick,coverage,lead,0,0});
    if(variable) w.costMs+=.25*(direct->predictions.back()[1]-w.costMs);
    const bool approved=w.checkingMotion && votes[w.tiles+1]!=0;
    const bool regional=coverage<.05 && variable && moved>=12 &&
                        (w.checkingMotion && !verification.handle?approved:localSupport(votes));
    if(w.checkingMotion && verification.handle) {
        if(moved!=votes[w.tiles] || approved!=(coverage>=.05 || regional))
            throw std::runtime_error("Sparse Framewarp check disagrees with full resolve");
        ++direct->warpAudits;
    }
    if(regional) ++g.regional;
    else if(coverage<.05 || (w.checkingMotion && !approved)){
        if(w.supported<2 || w.quiet) w.supported=0;
        ++direct->warpStatic;
        // Stop moving whole HDR frames for static or unsupported material.
        if(++w.quiet>=3) {w.skip=4;w.quiet=0;}
        return false;
    }
    w.quiet=0;
    if(w.precheck) w.supported=std::min(w.supported+1,2u);
    if(trial.warp!=2) return false;
    for(;;){
        if(age()>limit || !active()){++g.retirement;++direct->warpLate;return false;}
        if(age()>=due){
            auto r=vkWaitForPresentKHR(dev,chain,displayId,0);
            if(r==VK_SUCCESS) break;
            if(r==VK_ERROR_OUT_OF_DATE_KHR) return false;
            if(r!=VK_TIMEOUT) check(r,"warp retirement");
        }
        if(interrupted(DWORD(std::max(1.,due-age())))) return true;
    }
    if(!active() || age()>limit){++g.retirement;++direct->warpLate;return false;}
    if(interrupted(0)) return true;
    uint32_t i{};
    auto r=vkAcquireNextImageKHR(dev,chain,0,w.available,VK_NULL_HANDLE,&i);
    if(r==VK_NOT_READY || r==VK_TIMEOUT || r==VK_ERROR_OUT_OF_DATE_KHR){++g.acquire;++direct->warpBusy;return false;}
    if(r!=VK_SUBOPTIMAL_KHR) check(r,"warp acquire");
    showWarp(i,direct->predictions.back());
    return false;
}
