// Included once inside main for the HEXEN_FRAMEWARP build only.
// r25 driver for the three-stage predictor, sharing the native ICD bindings,
// allocator and queue with vulkan_qcom_ip_probe. No WGC or presentation.
auto ok=[](VkResult rc,const char* name){
    if(rc!=VK_SUCCESS) throw std::runtime_error(std::string(name)+" failed: "+std::to_string(rc));
};
#define WFN(fn) auto p_##fn=reinterpret_cast<PFN_##fn>(p_vkGetDeviceProcAddr(dev,#fn)); if(!p_##fn) throw std::runtime_error(#fn)
WFN(vkCreateQueryPool); WFN(vkDestroyQueryPool); WFN(vkGetQueryPoolResults);
WFN(vkCmdWriteTimestamp); WFN(vkCmdResetQueryPool);
#undef WFN
const uint32_t W=width,H=height,X=(width+scale-1)/scale,Y=(height+scale-1)/scale;
const uint32_t cols=(X+7)/8,rows=(Y+7)/8;
const VkDeviceSize bytes=VkDeviceSize(W)*H*8;
const auto rgba=VK_FORMAT_R16G16B16A16_SFLOAT;
const auto gray=VK_FORMAT_R8_UNORM;
auto check_format=[&](VkFormat fmt,VkFormatFeatureFlags2 bits){
    VkFormatProperties3 p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,&p3};
    p_vkGetPhysicalDeviceFormatProperties2(pd,fmt,&p2);
    if((p3.optimalTilingFeatures&bits)!=bits) throw std::runtime_error("Missing format capability");
};
check_format(rgba,VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT|
                  VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
check_format(gray,VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT|
                  VK_FORMAT_FEATURE_2_BLOCK_MATCHING_BIT_QCOM);
if(!qps[fam].timestampValidBits || !cmd || !fence || !bm_sampler ||
   (gather && (!win_sampler || ip2p.maxBlockMatchWindow.width<9 || ip2p.maxBlockMatchWindow.height<9)))
    throw std::runtime_error("Missing framewarp queue or sampler capabilities");
VkQueryPool timers{};
VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
qi.queryType=VK_QUERY_TYPE_TIMESTAMP; qi.queryCount=4;
ok(p_vkCreateQueryPool(dev,&qi,nullptr,&timers),"timestamps");
undo.fns.push_back([=]{p_vkDestroyQueryPool(dev,timers,nullptr);});
VkSampler sampler{};
VkSamplerCreateInfo linear=bsi;
linear.flags=0; linear.unnormalizedCoordinates=VK_FALSE;
linear.minFilter=linear.magFilter=VK_FILTER_LINEAR;
ok(p_vkCreateSampler(dev,&linear,nullptr,&sampler),"warp sampler");
undo.fns.push_back([=]{p_vkDestroySampler(dev,sampler,nullptr);});
// Keep history refinement linear. Only the final projection of the
// latest image uses the selected filter, including streaming rotation.
VkSampler projection=sampler;
if(cubic>=0) {
    VkSamplerCubicWeightsCreateInfoQCOM weightsInfo{VK_STRUCTURE_TYPE_SAMPLER_CUBIC_WEIGHTS_CREATE_INFO_QCOM,
        nullptr,VkCubicFilterWeightsQCOM(cubic)};
    VkSamplerCreateInfo ci=linear;
    ci.minFilter=ci.magFilter=VK_FILTER_CUBIC_EXT;
    ci.pNext=&weightsInfo;
    ok(p_vkCreateSampler(dev,&ci,nullptr,&projection),"cubic sampler");
    undo.fns.push_back([=]{p_vkDestroySampler(dev,projection,nullptr);});
}
VkImage im[7]{};
VkImageView view[7]{};
for(int i=0;i<3;i++)
    make_img(W,H,rgba,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,im[i],view[i]);
make_img(3*X,Y+((field || hierarchy)?(Y+1)/2:0),gray,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|
         VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM,im[3],view[3]);
view[4]=view[3];
make_img(hierarchy?2*cols:cols,rows+(hierarchy?(rows+1)/2:field?(rows+7)/8:0),rgba,VK_IMAGE_USAGE_STORAGE_BIT,im[5],view[5]);
make_img(W,H,rgba,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,im[6],view[6]);
VkDescriptorSetLayoutBinding bindings[7]{};
VkDescriptorImageInfo descriptors[7]{};
for(uint32_t i=0;i<7;i++){
    const bool tex=i<3||i==4;
    bindings[i]={i,tex?VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                 1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    auto s=i==4?(gather?win_sampler:bm_sampler):sampler;
    descriptors[i]={tex?s:VK_NULL_HANDLE,view[i],VK_IMAGE_LAYOUT_GENERAL};
}
VkDescriptorSetLayout sl{};
VkDescriptorSetLayoutCreateInfo sc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,nullptr,0,7,bindings};
ok(p_vkCreateDescriptorSetLayout(dev,&sc,nullptr,&sl),"descriptors");
undo.fns.push_back([=]{p_vkDestroyDescriptorSetLayout(dev,sl,nullptr);});
VkDescriptorPool pool{};
VkDescriptorPoolSize counts[]={{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,4},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3}};
VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,nullptr,0,1,2,counts};
if(cubic>=0) {
    pi.maxSets=2;
    for(auto& c:counts) c.descriptorCount*=2;
}
ok(p_vkCreateDescriptorPool(dev,&pi,nullptr,&pool),"pool");
undo.fns.push_back([=]{p_vkDestroyDescriptorPool(dev,pool,nullptr);});
VkDescriptorSet ds{};
VkDescriptorSetAllocateInfo sa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,nullptr,pool,1,&sl};
ok(p_vkAllocateDescriptorSets(dev,&sa,&ds),"set");
VkDescriptorSet resolveSet=ds;
if(cubic>=0) ok(p_vkAllocateDescriptorSets(dev,&sa,&resolveSet),"projection set");
VkWriteDescriptorSet writes[7]{};
for(uint32_t i=0;i<7;i++)
    writes[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,ds,i,0,1,bindings[i].descriptorType,&descriptors[i]};
p_vkUpdateDescriptorSets(dev,7,writes,0,nullptr);
struct Params { int w,h,scale; float lead; int reuse,head; float priorRatio; };
VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(Params)};
VkPipelineLayout layout{};
VkPipelineLayoutCreateInfo lc{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,nullptr,0,1,&sl,1,&pc};
ok(p_vkCreatePipelineLayout(dev,&lc,nullptr,&layout),"layout");
undo.fns.push_back([=]{p_vkDestroyPipelineLayout(dev,layout,nullptr);});
auto pipeline=[&](const auto& code) {
    VkShaderModule mod{};
    VkShaderModuleCreateInfo mc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,nullptr,0,sizeof(code),code};
    ok(p_vkCreateShaderModule(dev,&mc,nullptr,&mod),"module");
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,mod,"main"};
    ci.layout=layout;
    VkPipeline pipe{};
    auto rc=p_vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&ci,nullptr,&pipe);
    p_vkDestroyShaderModule(dev,mod,nullptr);
    ok(rc,"pipeline");
    undo.fns.push_back([=]{p_vkDestroyPipeline(dev,pipe,nullptr);});
    return pipe;
};
const auto seeds=singleSeeds?pipeline(warp_single_seeds):field?pipeline(warp_seeds):VkPipeline{};
const auto convert=(hierarchy || field)?pipeline(warp_pyramid):pipeline(warp_luma);
const auto resolve=bounded?pipeline(warp_bounded):field?pipeline(warp_regional):hierarchy?pipeline(warp_wide):pipeline(warp_resolve);
const auto coarse=hierarchy?pipeline(warp_coarse):VkPipeline{};
const auto recenter=hierarchy?pipeline(warp_recenter):VkPipeline{};
const auto search=adaptive?pipeline(warp_adaptive):field?pipeline(warp_field):scalar?pipeline(warp_reference):patch?pipeline(warp_patch):gather?pipeline(warp_gather):pipeline(warp_match);
VkBuffer staging{};
void* mapped=nullptr;
make_staging(stream?bytes:3*bytes,staging,mapped);
std::ifstream src(input,std::ios::binary|std::ios::ate);
const auto length=std::streamoff(src.tellg());
if(!src || length<std::streamoff(3*bytes) || length%bytes || (!stream && length!=std::streamoff(3*bytes)))
    throw std::runtime_error("Invalid packed RGBA16F sequence");
const auto frame_count=length/bytes;
src.seekg(0);
std::ofstream dst(result,std::ios::binary);
if(!dst) throw std::runtime_error("Cannot open output");
auto begin=[&] {
    ok(p_vkResetCommandBuffer(cmd,0),"reset");
    VkCommandBufferBeginInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    ok(p_vkBeginCommandBuffer(cmd,&ci),"begin");
};
auto run=[&] {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount=1; si.pCommandBuffers=&cmd;
    ok(p_vkResetFences(dev,1,&fence),"reset fence");
    ok(p_vkQueueSubmit(queue,1,&si,fence),"submit");
    auto rc=p_vkWaitForFences(dev,1,&fence,VK_TRUE,5000000000ULL);
    if(rc!=VK_SUCCESS) p_vkDeviceWaitIdle(dev);
    ok(rc,"wait");
};
constexpr auto compute=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr auto copy=VK_PIPELINE_STAGE_2_TRANSFER_BIT;
constexpr auto read=VK_ACCESS_2_SHADER_READ_BIT,write=VK_ACCESS_2_SHADER_WRITE_BIT;
constexpr auto general=VK_IMAGE_LAYOUT_GENERAL;
VkBufferImageCopy region{};
region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
region.imageExtent={W,H,1};
auto upload=[&](int i){
    // Only overwrite a slot after the preceding submission has retired.
    img_bar(im[i],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,0,0,copy,VK_ACCESS_2_TRANSFER_WRITE_BIT);
    region.bufferOffset=stream?0:bytes*i;
    p_vkCmdCopyBufferToImage(cmd,staging,im[i],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
    img_bar(im[i],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,general,copy,VK_ACCESS_2_TRANSFER_WRITE_BIT,compute,read);
};
auto read_frames=[&](int n){
    if(!src.read(static_cast<char*>(mapped),n*bytes)) throw std::runtime_error("Truncated input");
};
if(stream){
    for(int i=0;i<3;i++){
        read_frames(1);
        begin();
        upload(i);
        ok(p_vkEndCommandBuffer(cmd),"upload frame");
        run();
    }
    begin();
}else{
    read_frames(3);
    begin();
    for(int i=0;i<3;i++) upload(i);
}
for(int i:{3,5,6}) img_bar(im[i],VK_IMAGE_LAYOUT_UNDEFINED,general,0,0,compute,write);
ok(p_vkEndCommandBuffer(cmd),"upload");
run();
auto record=[&](bool reuse,int head=0){
    begin();
    for(int i=0;i<3;i++) descriptors[i].imageView=view[(head+i)%3];
    p_vkUpdateDescriptorSets(dev,3,writes,0,nullptr);
    if(cubic>=0){
        for(auto& write:writes) write.dstSet=resolveSet;
        descriptors[2].sampler=projection;
        p_vkUpdateDescriptorSets(dev,7,writes,0,nullptr);
        descriptors[2].sampler=sampler;
        for(auto& write:writes) write.dstSet=ds;
    }
    p_vkCmdResetQueryPool(cmd,timers,0,4);
    auto stamp=[&](uint32_t i){p_vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,timers,i);};
    auto dispatch=[&](VkPipeline pipe,uint32_t w,uint32_t h){
        p_vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipe);
        p_vkCmdDispatch(cmd,(w+7)/8,(h+7)/8,1);
    };
    p_vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&ds,0,nullptr);
    Params params{width,height,scale,lead,reuse?1:0,head,priorRatio};
    p_vkCmdPushConstants(cmd,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(params),&params);
    stamp(0);
    dispatch(convert,X,Y);
    img_bar(im[3],general,general,compute,write,compute,read);
    stamp(1);
    if(field){
        dispatch(seeds,(cols+7)/8,(rows+7)/8);
        img_bar(im[5],general,general,compute,write,compute,read|write);
    }
    dispatch(search,cols,rows);
    if(hierarchy){
        dispatch(coarse,(cols+1)/2,(rows+1)/2);
        img_bar(im[5],general,general,compute,write,compute,read|write);
        dispatch(recenter,cols,rows);
    }
    img_bar(im[5],general,general,compute,write,compute,read);
    stamp(2);
    if(cubic>=0) p_vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&resolveSet,0,nullptr);
    dispatch(resolve,W,H);
    stamp(3);
    ok(p_vkEndCommandBuffer(cmd),"record");
};
record(false);
if(!stream){
    run();
    if(cache) record(true);
    for(int i=0;i<4;i++) run();
}
auto download=[&] {
    begin();
    region.bufferOffset=0;
    img_bar(im[6],general,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,compute,write,copy,VK_ACCESS_2_TRANSFER_READ_BIT);
    p_vkCmdCopyImageToBuffer(cmd,im[6],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,staging,1,&region);
    img_bar(im[6],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,general,copy,VK_ACCESS_2_TRANSFER_READ_BIT,compute,write);
    ok(p_vkEndCommandBuffer(cmd),"readback");
    run();
    if(!dst.write(static_cast<char*>(mapped),bytes)) throw std::runtime_error("Cannot save prediction");
};
std::vector<double> stages[5];
uint64_t mask=~uint64_t(0)>>(64-qps[fam].timestampValidBits);
auto wall_ms=[](){
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    return ((uint64_t(ft.dwHighDateTime)<<32)|ft.dwLowDateTime)/10000-11644473600000ULL;
};
HANDLE timer=nullptr;
if(rate){
    timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    if(!timer) throw std::runtime_error("No high-resolution timer");
    undo.fns.push_back([timer]{CloseHandle(timer);});
}
int64_t slot=0,missed=0;
const auto wall_start=wall_ms();
auto start=qpc_now();
do {
    auto before=qpc_now();
    run();
    stages[4].push_back((qpc_now()-before)*1000./hz);
    uint64_t ticks[4]{};
    ok(p_vkGetQueryPoolResults(dev,timers,0,4,sizeof(ticks),ticks,8,VK_QUERY_RESULT_64_BIT),"read timestamps");
    for(int j=0;j<4;j++){
        auto diff=(ticks[j==3?3:j+1]-ticks[j==3?0:j])&mask;
        stages[j].push_back(double(diff)*prop2.properties.limits.timestampPeriod*1e-6);
    }
    if(rate){
        // Sleep to absolute slot boundaries. A late frame cannot cause a catch-up burst.
        const int64_t now=qpc_now()-start;
        const int64_t next=now*rate/hz+1;
        missed+=next-slot-1;
        slot=next;
        LARGE_INTEGER due{};
        due.QuadPart=-std::max<int64_t>(1,(slot*hz/rate-now)*10000000/hz);
        if(!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) || WaitForSingleObject(timer,2000)!=WAIT_OBJECT_0)
            throw std::runtime_error("Pacing wait failed");
    }
    if(stream){
        download();
        const auto done=stages[0].size();
        if(done>=frame_count-2) break;
        read_frames(1);
        begin();
        upload(int((done-1)%3));
        ok(p_vkEndCommandBuffer(cmd),"advance history");
        run();
        record(cache,int(done%3));
    }
} while(stream || (search_seconds ? qpc_now()-start<hz*search_seconds : stages[0].size()<size_t(repeats)));
const double elapsed=double(qpc_now()-start)/hz;
const auto wall_end=wall_ms();
if(!stream) download();
dst.close();
if(!dst) throw std::runtime_error("Cannot finish output");
Json report={{"device",prop2.properties.deviceName},{"driver",prop2.properties.driverVersion},
    {"loop_ms",{wall_start,wall_end}},
    {"stream",stream},{"real_inputs",frame_count},
    {"rate_hz",rate},{"missed",missed},
    {"bounded",bounded},{"cubic",cubic},{"method",adaptive?"adaptive":singleSeeds?"field-single":field?"field":hierarchy?"hierarchy":scalar?"scalar":patch?"patch":gather?"gather":"qcom"},{"scale",scale},{"cache",cache},{"lead",lead},{"prior_ratio",priorRatio},
    {"size",{width,height}},{"seconds",elapsed},{"luma",stats_ms(stages[0])},
    {"match",stats_ms(stages[1])},{"resolve",stats_ms(stages[2])},{"gpu",stats_ms(stages[3])},
    {"submission",stats_ms(stages[4])}};
std::cout<<report.dump()<<std::endl;
