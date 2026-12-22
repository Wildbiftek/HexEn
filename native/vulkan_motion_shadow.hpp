// Private Renderer members for the source-only Qualcomm motion experiment.
// The display pipelines never bind this descriptor set.
struct MotionSlot {
    VkDescriptorSet set{};
    VkImage atlas{};
    VkImageView view{};
    VkDeviceMemory memory{};
    Buffer result{},scratch{};
    int test=-1;
} motion[3];
VkPipelineLayout motionLayout{};
VkDescriptorSetLayout motionSet{};
VkDescriptorPool motionPool{};
VkSampler motionSampler{};
VkPipeline motionConvert{},motionSearch{};
uint32_t blocks=0,fixtureIndex=0;
struct MotionParams {
    int w,h,pitch,offset;
    float dx,dy;
    int step,test;
};
static_assert(sizeof(MotionParams)==32);

void collect_motion(int slot) {
    auto& m=motion[slot];
    if(m.test<0) return;
    auto& counters=(*motionStats)[m.test];
    ++counters[0];
    counters[1]+=blocks;
    auto words=static_cast<const uint32_t*>(m.result.mapped);
    for(uint32_t i=0;i<blocks;i++) {
        uint32_t bits=words[i]&0xffff;
        while(bits) {
            ++counters[2+__builtin_ctz(bits)];
            bits&=bits-1;
        }
    }
    m.test=-1;
}

void destroy_motion(bool idle) {
    if(motionPool) vkDestroyDescriptorPool(dev,motionPool,nullptr);
    for(int i=0;i<3;i++) {
        auto& m=motion[i];
        if(idle) collect_motion(i);
        if(m.scratch.handle) vkDestroyBuffer(dev,m.scratch.handle,nullptr);
        if(m.scratch.mem) vkFreeMemory(dev,m.scratch.mem,nullptr);
        if(m.result.mapped) vkUnmapMemory(dev,m.result.mem);
        if(m.result.handle) vkDestroyBuffer(dev,m.result.handle,nullptr);
        if(m.result.mem) vkFreeMemory(dev,m.result.mem,nullptr);
        if(m.view) vkDestroyImageView(dev,m.view,nullptr);
        if(m.atlas) vkDestroyImage(dev,m.atlas,nullptr);
        if(m.memory) vkFreeMemory(dev,m.memory,nullptr);
    }
    if(motionSampler) vkDestroySampler(dev,motionSampler,nullptr);
    if(motionSearch) vkDestroyPipeline(dev,motionSearch,nullptr);
    if(motionConvert) vkDestroyPipeline(dev,motionConvert,nullptr);
    if(motionLayout) vkDestroyPipelineLayout(dev,motionLayout,nullptr);
    if(motionSet) vkDestroyDescriptorSetLayout(dev,motionSet,nullptr);
}

void init_motion(VkPhysicalDevice pd,int w,int h,int pitch,int offset) {
    const int step=shadow==Coarse?16:8;
    blocks=((w+step-1)/step)*((h+step-1)/step);
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType=VK_IMAGE_TYPE_2D;
    image.format=VK_FORMAT_R8_UNORM;
    image.extent={uint32_t(2*w),uint32_t(h),1};
    image.mipLevels=image.arrayLayers=1;
    image.samples=VK_SAMPLE_COUNT_1_BIT;
    image.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM;
    VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,nullptr,
        image.format,image.imageType,image.tiling,image.usage,0};
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    check(vkGetPhysicalDeviceImageFormatProperties2(pd,&query,&props),"R8 shadow atlas support");
    if(props.imageFormatProperties.maxExtent.width<image.extent.width ||
       props.imageFormatProperties.maxExtent.height<image.extent.height)
        throw std::runtime_error("Shadow atlas exceeds image limits");

    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.flags=VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
    sampler.addressModeU=sampler.addressModeV=sampler.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.unnormalizedCoordinates=VK_TRUE;
    VkSamplerBlockMatchWindowCreateInfoQCOM window{VK_STRUCTURE_TYPE_SAMPLER_BLOCK_MATCH_WINDOW_CREATE_INFO_QCOM,
        nullptr,{9,9},VK_BLOCK_MATCH_WINDOW_COMPARE_MODE_MIN_QCOM};
    if(trial.window) sampler.pNext=&window;
    check(vkCreateSampler(dev,&sampler,nullptr,&motionSampler),"shadow sampler");
    VkDescriptorSetLayoutBinding b[7]{};
    for(uint32_t j=0;j<6;j++) b[j]={j,j<4?VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        j==4?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    b[6]={6,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    const uint32_t bindings=shadow==Tile?7:6;
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,nullptr,0,bindings,b};
    check(vkCreateDescriptorSetLayout(dev,&setInfo,nullptr,&motionSet),"shadow layout");
    VkDescriptorPoolSize counts[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,15},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3},
                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,3}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,nullptr,0,3,3,counts};
    check(vkCreateDescriptorPool(dev,&poolInfo,nullptr,&motionPool),"shadow pool");
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(MotionParams)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,nullptr,0,1,&motionSet,1,&range};
    check(vkCreatePipelineLayout(dev,&pl,nullptr,&motionLayout),"shadow pipeline layout");
    if(shadow==Tile) {
        compile(motionConvert,"main",shadowLumaTile_spv,motionLayout);
        compile(motionSearch,"main",shadowMatchTile_spv,motionLayout);
    } else {
        compile(motionConvert,"main",shadowLuma_spv,motionLayout);
        if(trial.window) compile(motionSearch,"main",shadowWindow_spv,motionLayout);
        else compile(motionSearch,"main",shadowMatch_spv,motionLayout);
    }
    for(int i=0;i<3;i++) {
        auto& m=motion[i];
        check(vkCreateImage(dev,&image,nullptr,&m.atlas),"shadow atlas");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev,m.atlas,&req);
        auto bytes=req.size;
        for(uint32_t j=0;j<memory.memoryTypeCount;j++) {
            const auto& t=memory.memoryTypes[j];
            const auto& heap=memory.memoryHeaps[t.heapIndex];
            if(!(req.memoryTypeBits&(1u<<j)) || !bytes || bytes>heap.size ||
               (heap.flags&VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) ||
               !(t.propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,bytes,j};
            check(vkAllocateMemory(dev,&ai,nullptr,&m.memory),"shadow memory");
            break;
        }
        if(!m.memory) throw std::runtime_error("Missing atlas memory type");
        check(vkBindImageMemory(dev,m.atlas,m.memory,0),"bind shadow atlas");
        if(i==0) std::fprintf(stderr,"[vk-shadow] grid=%dx%d step=%d atlas=%llu tile=%d\n",
                              w,h,step,(unsigned long long)bytes,shadow==Tile);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=m.atlas; vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=image.format;
        vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        check(vkCreateImageView(dev,&vi,nullptr,&m.view),"shadow view");
        allocate(m.result,blocks*4);
        if(shadow==Tile) allocate_tile(m.scratch,gridBytes*2);
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,nullptr,motionPool,1,&motionSet};
        check(vkAllocateDescriptorSets(dev,&alloc,&m.set),"shadow set");
        auto& s=slots[i];
        VkDescriptorBufferInfo bufs[]={{s.data[3].handle,0,VkDeviceSize(pitch)*(offset+h)*8},
                                       {s.data[1].handle,0,gridBytes},{s.data[4].handle,0,VK_WHOLE_SIZE},
                                       {m.result.handle,0,blocks*4}};
        VkDescriptorImageInfo imgs[]={{VK_NULL_HANDLE,m.view,VK_IMAGE_LAYOUT_GENERAL},
                                      {motionSampler,m.view,VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[7]{};
        for(uint32_t j=0;j<6;j++) writes[j]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,m.set,j,0,1,
                                            b[j].descriptorType,j>=4?&imgs[j-4]:nullptr,j<4?&bufs[j]:nullptr};
        VkDescriptorBufferInfo scratch{m.scratch.handle,0,gridBytes*2};
        if(shadow==Tile) writes[6]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,m.set,6,0,1,
                                    b[6].descriptorType,nullptr,&scratch};
        vkUpdateDescriptorSets(dev,bindings,writes,0,nullptr);
    }
}

void record_motion(VkCommandBuffer cmd) {
    auto& m=motion[index];
    const int test=shadow==Fixtures?1+int(fixtureIndex++%7):0;
    MotionParams p{params.gridW,params.gridH,std::max(params.firstW,params.gridW),params.firstH,
                   params.dx,params.dy,shadow==Coarse?16:8,shadow==Tile?(verification.handle?-2:-1):shadow==Audit?-1:test};
    if(shadow==Tile) {
        VkTileMemoryBindInfoQCOM tile{VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM,nullptr,m.scratch.mem};
        bindTile(cmd,&tile);
    }
    constexpr auto stage=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout=VK_IMAGE_LAYOUT_GENERAL;
    bar.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    bar.srcQueueFamilyIndex=bar.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    bar.image=m.atlas;
    bar.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,stage,0,0,nullptr,0,nullptr,1,&bar);
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,motionLayout,0,1,&m.set,0,nullptr);
    vkCmdPushConstants(cmd,motionLayout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,motionConvert);
    vkCmdDispatch(cmd,(p.w+7)/8,(p.h+7)/8,1);
    bar.oldLayout=bar.newLayout;
    bar.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    VkMemoryBarrier cache{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cmd,stage,stage,0,shadow==Tile?1:0,&cache,0,nullptr,1,&bar);
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,motionSearch);
    vkCmdDispatch(cmd,(p.w+p.step*8-1)/(p.step*8),(p.h+p.step*8-1)/(p.step*8),1);
    // The normal host barrier and final slot fence cover the diagnostic words.
    m.test=test;
    vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(Frame),&params);
}
