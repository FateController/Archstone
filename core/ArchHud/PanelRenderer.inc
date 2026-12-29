struct PanelRenderer {
    struct Upload {
        vk::Buffer buffer{};
        vk::DeviceMemory memory{};
        void* mapped=nullptr;

        size_t capacity=0;
        uint32_t revision=0;
    };
    struct Slot { Upload menu, fps; };
    std::unordered_map<VkCommandBuffer,Slot> slots;
    GraphicContext& graphics;
    vk::Device device;
    vk::DescriptorSetLayout descriptors{};
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{};
    explicit PanelRenderer(GraphicContext& g): graphics(g),device(g.device) {}
    void release(Upload& u) {
        if (u.mapped) device.unmapMemory(u.memory);
        if (u.buffer) device.destroyBuffer(u.buffer,nullptr);
        if (u.memory) device.freeMemory(u.memory,nullptr);
        u={};
    }
    ~PanelRenderer() {
        for (auto& entry:slots) {
            release(entry.second.menu);
            release(entry.second.fps);
        }
        if (pipeline) device.destroyPipeline(pipeline,nullptr);
        if (layout) device.destroyPipelineLayout(layout,nullptr);
        if (descriptors) device.destroyDescriptorSetLayout(descriptors,nullptr);
    }
    bool reserve(Upload& u,size_t bytes) {
        if (u.capacity>=bytes) return true;
        release(u);
        vk::BufferCreateInfo info{};
        info.size=bytes;
        info.usage=vk::BufferUsageFlagBits::eStorageBuffer;
        if (device.createBuffer(&info,nullptr,&u.buffer)!=vk::Result::eSuccess) return false;
        vk::MemoryRequirements req{};
        device.getBufferMemoryRequirements(u.buffer,&req);
        vk::PhysicalDeviceMemoryProperties props{};
        graphics.physical_device.getMemoryProperties(&props);
        const auto flags=vk::MemoryPropertyFlagBits::eHostVisible|vk::MemoryPropertyFlagBits::eHostCoherent;
        uint32_t i=0;
        while (i<props.memoryTypeCount && (!(req.memoryTypeBits & (1u<<i)) ||
               (props.memoryTypes[i].propertyFlags & flags)!=flags)) ++i;
        if (i==props.memoryTypeCount) return false;
        vk::MemoryAllocateInfo alloc{};
        alloc.allocationSize=req.size;
        alloc.memoryTypeIndex=i;
        if (device.allocateMemory(&alloc,nullptr,&u.memory)!=vk::Result::eSuccess ||
            device.bindBufferMemory(u.buffer,u.memory,0)!=vk::Result::eSuccess ||
            device.mapMemory(u.memory,0,bytes,{},&u.mapped)!=vk::Result::eSuccess) return false;
        u.capacity=bytes;
        return true;
    }
    bool init(vk::Format format) {
        static const uint32_t vert[] =
#include "vert.inc"
        ;
        static const uint32_t frag[] =
#include "frag.inc"
        ;
        vk::PushConstantRange range{vk::ShaderStageFlagBits::eFragment,0,16};
        vk::PipelineLayoutCreateInfo li{};
        vk::DescriptorSetLayoutBinding binding{0,vk::DescriptorType::eStorageBuffer,1,vk::ShaderStageFlagBits::eFragment};
        vk::DescriptorSetLayoutCreateInfo di{};
        di.flags=vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
        di.bindingCount=1;
        di.pBindings=&binding;
        if (device.createDescriptorSetLayout(&di,nullptr,&descriptors)!=vk::Result::eSuccess) return false;
        li.setLayoutCount=1;
        li.pSetLayouts=&descriptors;
        li.pushConstantRangeCount=1;
        li.pPushConstantRanges=&range;
        if (device.createPipelineLayout(&li,nullptr,&layout)!=vk::Result::eSuccess) return false;
        vk::PipelineShaderStageCreateInfo stages[2]{};
        for (int i=0;i<2;++i) {
            vk::ShaderModuleCreateInfo shader{};
            shader.pCode=i?frag:vert;
            shader.codeSize=i?sizeof(frag):sizeof(vert);
            stages[i].stage=i?vk::ShaderStageFlagBits::eFragment:vk::ShaderStageFlagBits::eVertex;
            stages[i].pName="main";
            if (device.createShaderModule(&shader,nullptr,&stages[i].module)!=vk::Result::eSuccess) {
                if (i) device.destroyShaderModule(stages[0].module,nullptr);
                return false;
            }
        }
        vk::PipelineVertexInputStateCreateInfo vi{};
        vk::PipelineInputAssemblyStateCreateInfo ia{};
        ia.topology=vk::PrimitiveTopology::eTriangleList;
        vk::PipelineViewportStateCreateInfo vp{};
        vp.viewportCount=vp.scissorCount=1;
        vk::PipelineRasterizationStateCreateInfo rs{};
        rs.lineWidth=1.f;
        vk::PipelineMultisampleStateCreateInfo ms{};
        ms.rasterizationSamples=vk::SampleCountFlagBits::e1;
        vk::PipelineColorBlendAttachmentState blend{};
        blend.blendEnable=true;
        blend.srcColorBlendFactor=blend.srcAlphaBlendFactor=vk::BlendFactor::eOne;
        blend.dstColorBlendFactor=blend.dstAlphaBlendFactor=vk::BlendFactor::eOneMinusSrcAlpha;
        blend.colorWriteMask=vk::ColorComponentFlags(15);
        vk::PipelineColorBlendStateCreateInfo cb{};
        cb.attachmentCount=1;
        cb.pAttachments=&blend;
        vk::DynamicState states[]={vk::DynamicState::eViewport,vk::DynamicState::eScissor};
        vk::PipelineDynamicStateCreateInfo dyn{};
        dyn.dynamicStateCount=2;
        dyn.pDynamicStates=states;
        vk::PipelineRenderingCreateInfo rendering{};
        rendering.colorAttachmentCount=1;
        rendering.pColorAttachmentFormats=&format;
        vk::GraphicsPipelineCreateInfo info{};
        info.pNext=&rendering;
        info.stageCount=2;
        info.pStages=stages;
        info.pVertexInputState=&vi;
        info.pInputAssemblyState=&ia;
        info.pViewportState=&vp;
        info.pRasterizationState=&rs;
        info.pMultisampleState=&ms;
        info.pColorBlendState=&cb;
        info.pDynamicState=&dyn;
        info.layout=layout;
        auto result=device.createGraphicsPipelines({},1,&info,nullptr,&pipeline);
        for (auto& stage:stages) device.destroyShaderModule(stage.module,nullptr);
        return result==vk::Result::eSuccess;
    }
    void draw(vk::CommandBuffer cmd,vk::Extent2D extent,bool fps) {
        auto& slot=slots[static_cast<VkCommandBuffer>(cmd)];
        auto& u=fps?slot.fps:slot.menu;
        ArchHud::Plane p{};
        {
            ArchHud::Lock lock;
            if (!lock.data) return;
            p=fps?lock.data->frame.fps:lock.data->frame.menu;
            if (p.width<=0 || p.height<=0 || p.left<0 || p.top<0 ||
                p.left+p.width>int(extent.width) || p.top+p.height>int(extent.height)) return;
            size_t bytes=size_t(p.width)*p.height*4;
            if (!reserve(u,bytes)) return;
            if (u.revision!=p.revision) {
                std::memcpy(u.mapped,fps?lock.data->fps:lock.data->menu,bytes);
                u.revision=p.revision;
            }
        }
        struct Params { int x,y,width,fps; };
        Params params{p.left,p.top,p.width,int(fps)};
        vk::Viewport vp{0,0,float(extent.width),float(extent.height),0,1};
        vk::Rect2D clip{{p.left,p.top},{uint32_t(p.width),uint32_t(p.height)}};
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics,pipeline);
        vk::DescriptorBufferInfo buffer{u.buffer,0,size_t(p.width)*p.height*4};
        vk::WriteDescriptorSet write{};
        write.descriptorType=vk::DescriptorType::eStorageBuffer;
        write.descriptorCount=1;
        write.pBufferInfo=&buffer;
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics,layout,0,1,&write);
        cmd.setViewport(0,1,&vp);
        cmd.setScissor(0,1,&clip);
        cmd.pushConstants(layout,vk::ShaderStageFlagBits::eFragment,0,sizeof(params),&params);
        cmd.draw(3,1,0,0);
        static thread_local int lastWidth[2]{};
        if (lastWidth[fps]!=int(extent.width)) {
            lastWidth[fps]=int(extent.width);
            std::fprintf(stderr,"[original] %s %dx%d on %ux%u\n",fps?"fps":"menu",p.width,p.height,extent.width,extent.height);
        }
    }
    // [fondu-menu] (24/12) Fondu plein ecran noir premultiplie (1 ligne de extent.width pixels, width=0 -> index=px).
    void drawFade(vk::CommandBuffer cmd,vk::Extent2D extent,uint8_t alpha) {
        if (alpha==0 || extent.width==0 || extent.height==0) return;
        auto& slot=slots[static_cast<VkCommandBuffer>(cmd)];
        auto& u=slot.fps; // reutilise le tampon quand le fondu tourne (hors gameplay)
        const size_t bytes=size_t(extent.width)*4;
        if (!reserve(u,bytes)) return;
        const uint32_t px=uint32_t(alpha)<<24u;
        auto* dst=static_cast<uint32_t*>(u.mapped);
        for (uint32_t i=0;i<extent.width;++i) dst[i]=px;
        u.revision=0xFFFFFFFFFFFFFFFFull; // force re-copie du compteur FPS a l'image suivante
        struct Params { int x,y,width,fps; };
        Params params{0,0,0,0};
        vk::Viewport vp{0,0,float(extent.width),float(extent.height),0,1};
        vk::Rect2D clip{{0,0},extent};
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics,pipeline);
        vk::DescriptorBufferInfo buffer{u.buffer,0,bytes};
        vk::WriteDescriptorSet write{};
        write.descriptorType=vk::DescriptorType::eStorageBuffer;
        write.descriptorCount=1;
        write.pBufferInfo=&buffer;
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics,layout,0,1,&write);
        cmd.setViewport(0,1,&vp);
        cmd.setScissor(0,1,&clip);
        cmd.pushConstants(layout,vk::ShaderStageFlagBits::eFragment,0,sizeof(params),&params);
        cmd.draw(3,1,0,0);
    }
};
