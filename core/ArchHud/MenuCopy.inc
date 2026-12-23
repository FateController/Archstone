static void copyOriginalMenu(HWND window, int width, int height) {
    if (width<=0 || height<=0 || size_t(width)*height>ArchHud::maxMenu) return;
    ID3D11Texture2D* source=nullptr;
    if (FAILED(g_menu_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&source)))) return;
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    auto& staging=stagingMenu;
    static ID3D11Device* owner=nullptr;
    static UINT lastWidth=0, lastHeight=0;
    if (staging && (owner!=g_menu_device || lastWidth!=desc.Width || lastHeight!=desc.Height)) {
        staging->Release();
        staging=nullptr;
    }
    if (!staging) {
        desc.BindFlags=0;
        desc.MiscFlags=0;
        desc.Usage=D3D11_USAGE_STAGING;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        g_menu_device->CreateTexture2D(&desc,nullptr,&staging);
        owner=g_menu_device;
        lastWidth=desc.Width;
        lastHeight=desc.Height;
    }
    if (staging) g_menu_ctx->CopyResource(staging,source);
    source->Release();
    if (!staging || desc.Width!=UINT(width) || desc.Height!=UINT(height)) return;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(g_menu_ctx->Map(staging,0,D3D11_MAP_READ,0,&mapped))) return;
    HRGN region=CreateRectRgn(0,0,0,0);
    if (region && GetWindowRgn(window,region)!=ERROR) {
        const DWORD size=GetRegionData(region,0,nullptr);
        std::vector<unsigned char> bytes(size);
        auto* data=reinterpret_cast<RGNDATA*>(bytes.data());
        if (size && GetRegionData(region,size,data)) {
            ArchHud::Lock lock;
            if (lock.data) {
                auto* out=lock.data->menu;
                std::memset(out,0,size_t(width)*height*4);
                auto* rects=reinterpret_cast<const RECT*>(data->Buffer);
                RECT bounds{0,0,width,height};
                for (DWORD i=0;i<data->rdh.nCount;++i) {
                    RECT r{};
                    if (!IntersectRect(&r,&bounds,&rects[i])) continue;
                    for (int y=r.top;y<r.bottom;++y) {
                        auto* row=static_cast<const unsigned char*>(mapped.pData)+y*mapped.RowPitch;
                        std::memcpy(out+y*width+r.left,row+r.left*4,(r.right-r.left)*4);
                    }
                }
                auto& p=lock.data->frame.menu;
                p={0,0,width,height,p.revision+1};
            }
        }
    }
    if (region) DeleteObject(region);
    g_menu_ctx->Unmap(staging,0);
}
