#pragma once
// [menu-i18n] 13 languages integrated in Demon's Souls Remake PS5 for the in-game F1 Archstone menu.
// Index order: 0=en, 1=fr, 2=es, 3=de, 4=it, 5=pt, 6=pl, 7=nl, 8=ru, 9=ja, 10=ko, 11=zh-Hans, 12=zh-Hant.
// Lookup key is the original French string used throughout DisplayWindow.cpp.
// Any untranslated/legacy string falls back to English (or the key itself).

#include <array>
#include <cctype>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace MenuI18n {

constexpr int kLangCount = 13;

inline constexpr const char* const kLangNames[kLangCount] = {
    "English", "Français", "Español", "Deutsch", "Italiano", "Português",
    "Polski", "Nederlands", "Русский", "日本語", "한국어", "简体中文", "繁體中文"
};

inline int ParseEnvLang(const char* v) {
    if (!v || !*v) return 0;
    auto eq2 = [&](char a, char b) {
        return std::tolower(static_cast<unsigned char>(v[0])) == a &&
               std::tolower(static_cast<unsigned char>(v[1])) == b;
    };
    if (eq2('f', 'r')) return 1;
    if (eq2('e', 's')) return 2;
    if (eq2('d', 'e')) return 3;
    if (eq2('i', 't')) return 4;
    if (eq2('p', 't')) return 5;
    if (eq2('p', 'l')) return 6;
    if (eq2('n', 'l')) return 7;
    if (eq2('r', 'u')) return 8;
    if (eq2('j', 'a')) return 9;
    if (eq2('k', 'o')) return 10;
    if (eq2('z', 'h')) {
        if (std::strstr(v, "Hant") || std::strstr(v, "hant") || std::strstr(v, "TW") || std::strstr(v, "HK")) return 12;
        return 11;
    }
    return 0;
}

struct Entry {
    const char* key; // French source key in DisplayWindow.cpp
    const char* tr[kLangCount]; // en, fr, es, de, it, pt, pl, nl, ru, ja, ko, zh-Hans, zh-Hant
};

inline const Entry kTable[] = {
    // Tabs
    { "Graphismes", { "Graphics", "Graphismes", "Gráficos", "Grafik", "Grafica", "Gráficos", "Grafika", "Grafisch", "Графика", "グラフィック", "그래픽", "画面", "畫面" } },
    { "Audio", { "Audio", "Audio", "Audio", "Audio", "Audio", "Áudio", "Dźwięk", "Audio", "Звук", "オーディオ", "오디오", "音频", "音訊" } },
    { "Jeu", { "Game", "Jeu", "Juego", "Spiel", "Gioco", "Jogo", "Gra", "Spel", "Игра", "ゲーム", "게임", "游戏", "遊戲" } },
    { "Commandes", { "Controls", "Commandes", "Controles", "Steuerung", "Comandi", "Controles", "Sterowanie", "Besturing", "Управление", "操作", "조작", "控制", "控制" } },
    { "Debug", { "Debug", "Debug", "Depuración", "Debug", "Debug", "Depuração", "Debug", "Debug", "Отладка", "デバッグ", "디버그", "调试", "除錯" } },

    // Sections
    { "Résolution et mise à l’échelle", { "Resolution and scaling", "Résolution et mise à l’échelle", "Resolución y escalado", "Auflösung und Skalierung", "Risoluzione e scaling", "Resolução e escala", "Rozdzielczość i skalowanie", "Resolutie en schaling", "Разрешение и масштабирование", "解像度とスケーリング", "해상도 및 스케일링", "分辨率与缩放", "解析度與縮放" } },
    { "Textures", { "Textures", "Textures", "Texturas", "Texturen", "Texture", "Texturas", "Tekstury", "Textures", "Текстуры", "テクスチャ", "텍스처", "纹理", "紋理" } },
    { "Lumière et relief", { "Light and relief", "Lumière et relief", "Iluminación y relieve", "Licht und Relief", "Luce e rilievo", "Iluminação e relevo", "Światło i relief", "Licht en reliëf", "Освещение и рельеф", "ライティングと凹凸", "조명 및 질감", "光照与凹凸", "光照與凹凸" } },
    { "Fréquence", { "Frame rate", "Fréquence", "Frecuencia", "Bildrate", "Frequenza", "Taxa de quadros", "Płynność", "Beeldsnelheid", "Частота кадров", "フレームレート", "프레임 속도", "帧率", "幀率" } },
    { "Génération d’images", { "Frame generation", "Génération d’images", "Generación de fotogramas", "Frame-Generierung", "Generazione fotogrammi", "Geração de quadros", "Generowanie klatek", "Frame-generatie", "Генерация кадров", "フレーム生成", "프레임 생성", "帧生成", "幀生成" } },
    { "Volume", { "Volume", "Volume", "Volumen", "Lautstärke", "Volume", "Volume", "Głośność", "Volume", "Громкость", "音量", "볼륨", "音量", "音量" } },
    { "Sortie", { "Output", "Sortie", "Salida", "Ausgabe", "Uscita", "Saída", "Wyjście", "Uitvoer", "Вывод", "出力", "출력", "输出", "輸出" } },
    { "Manette", { "Controller", "Manette", "Mando", "Controller", "Controller", "Controle", "Kontroler", "Controller", "Геймпад", "コントローラー", "컨트롤러", "手柄", "手把" } },
    { "Clavier et souris", { "Keyboard and mouse", "Clavier et souris", "Teclado y ratón", "Tastatur und Maus", "Tastiera e mouse", "Teclado e mouse", "Klawiatura i mysz", "Toetsenbord en muis", "Клавиатура и мышь", "キーボードとマウス", "키보드 및 마우스", "键盘与鼠标", "鍵盤與滑鼠" } },
    { "Menu Archstone", { "Archstone menu", "Menu Archstone", "Menú Archstone", "Archstone-Menü", "Menu Archstone", "Menu Archstone", "Menu Archstone", "Archstone-menu", "Меню Archstone", "Archstoneメニュー", "Archstone 메뉴", "Archstone 菜单", "Archstone 選單" } },
    { "Interface", { "Interface", "Interface", "Interfaz", "Oberfläche", "Interfaccia", "Interface", "Interfejs", "Interface", "Интерфейс", "インターフェース", "인터페이스", "界面", "介面" } },
    { "Session", { "Session", "Session", "Sesión", "Sitzung", "Sessione", "Sessão", "Sesja", "Sessie", "Сеанс", "セッション", "세션", "会话", "工作階段" } },
    { "Mesures", { "Measurements", "Mesures", "Mediciones", "Messwerte", "Misure", "Medições", "Pomiary", "Metingen", "Показатели", "計測", "측정", "性能监控", "效能監控" } },
    { "Moteur", { "Engine", "Moteur", "Motor", "Engine", "Motore", "Motor", "Silnik", "Engine", "Движок", "エンジン", "엔진", "引擎", "引擎" } },

    // Graphics row labels
    { "Préréglage", { "Preset", "Préréglage", "Preajuste", "Voreinstellung", "Predefinito", "Predefinição", "Ustawienie wstępne", "Voorinstelling", "Пресет", "プリセット", "프리셋", "预设", "預設" } },
    { "Résolution de sortie", { "Output resolution", "Résolution de sortie", "Resolución de salida", "Ausgabeauflösung", "Risoluzione di uscita", "Resolução de saída", "Rozdzielczość wyjściowa", "Uitvoerresolutie", "Выходное разрешение", "出力解像度", "출력 해상도", "输出分辨率", "輸出解析度" } },
    { "Mode d’affichage", { "Display mode", "Mode d’affichage", "Modo de pantalla", "Anzeigemodus", "Modalità schermo", "Modo de exibição", "Tryb wyświetlania", "Weergavemodus", "Режим экрана", "表示モード", "화면 모드", "显示模式", "顯示模式" } },
    { "Reconstruction", { "Upscaler", "Reconstruction", "Reescalado", "Upscaler", "Upscaler", "Upscaler", "Skalowanie", "Upscaler", "Апскейлер", "アップスケーラー", "업스케일러", "超分辨率", "超解析度" } },
    { "Mode DLSS", { "DLSS mode", "Mode DLSS", "Modo DLSS", "DLSS-Modus", "Modalità DLSS", "Modo DLSS", "Tryb DLSS", "DLSS-modus", "Режим DLSS", "DLSSモード", "DLSS 모드", "DLSS 模式", "DLSS 模式" } },
    { "Mode FSR", { "FSR mode", "Mode FSR", "Modo FSR", "FSR-Modus", "Modalità FSR", "Modo FSR", "Tryb FSR", "FSR-modus", "Режим FSR", "FSRモード", "FSR 모드", "FSR 模式", "FSR 模式" } },
    { "Modèle DLSS", { "DLSS model", "Modèle DLSS", "Modelo DLSS", "DLSS-Modell", "Modello DLSS", "Modelo DLSS", "Model DLSS", "DLSS-model", "Модель DLSS", "DLSSモデル", "DLSS 모델", "DLSS 模型", "DLSS 模型" } },
    { "Résolution 3D", { "3D resolution", "Résolution 3D", "Resolución 3D", "3D-Auflösung", "Risoluzione 3D", "Resolução 3D", "Rozdzielczość 3D", "3D-resolutie", "3D-разрешение", "3D解像度", "3D 해상도", "3D 渲染分辨率", "3D 渲染解析度" } },
    { "Netteté FSR", { "FSR sharpness", "Netteté FSR", "Nitidez FSR", "FSR-Schärfe", "Nitidezza FSR", "Nitidez FSR", "Ostrość FSR", "FSR-scherpte", "Резкость FSR", "FSRシャープネス", "FSR 선명도", "FSR 锐度", "FSR 銳利度" } },
    { "Finesse des textures", { "Texture sharpness", "Finesse des textures", "Nitidez de texturas", "Texturschärfe", "Nitidezza texture", "Nitidez das texturas", "Ostrość tekstur", "Textuurscherpte", "Чёткость текстур", "テクスチャ精細度", "텍스처 선명도", "纹理清晰度", "紋理清晰度" } },
    { "Qualité des textures", { "Texture quality", "Qualité des textures", "Calidad de texturas", "Texturqualität", "Qualità texture", "Qualidade das texturas", "Jakość tekstur", "Textuurkwaliteit", "Качество текстур", "テクスチャ品質", "텍스처 품질", "纹理质量", "紋理品質" } },
    { "Filtrage anisotrope", { "Anisotropic filtering", "Filtrage anisotrope", "Filtrado anisotrópico", "Anisotrope Filterung", "Filtro anisotropico", "Filtragem anisotrópica", "Filtrowanie anizotropowe", "Anisotrope filtering", "Анизотропная фильтрация", "異方性フィルタリング", "이방성 필터링", "各向异性过滤", "非等向性過濾" } },
    { "Relief (tessellation)", { "Relief (tessellation)", "Relief (tessellation)", "Relieve (teselación)", "Relief (Tessellation)", "Rilievo (tessellation)", "Relevo (tesselação)", "Relief (teselacja)", "Reliëf (tessellation)", "Рельеф (тесселяция)", "凹凸 (テッセレーション)", "질감 (테셀레이션)", "凹凸 (曲面细分)", "凹凸 (曲面細分)" } },
    { "Ombres des lumières", { "Light shadows", "Ombres des lumières", "Sombras de luces", "Lichtschatten", "Ombre luci", "Sombras de luzes", "Cienie świateł", "Lichtschaduwen", "Тени от ламп", "ライトの影", "조명 그림자", "光源阴影", "光源陰影" } },
    { "Ombres du soleil", { "Sun shadows", "Ombres du soleil", "Sombras del sol", "Sonnenschatten", "Ombre del sole", "Sombras do sol", "Cienie słoneczne", "Zonneschaduwen", "Солнечные тени", "太陽の影", "태양 그림자", "太阳阴影", "太陽陰影" } },
    { "Ombres de contact", { "Contact shadows", "Ombres de contact", "Sombras de contacto", "Kontaktschatten", "Ombre di contatto", "Sombras de contato", "Cienie kontaktowe", "Contactschaduwen", "Контактные тени", "コンタクトシャドウ", "접촉 그림자", "接触阴影", "接觸陰影" } },
    { "Ombrage ambiant", { "Ambient shading", "Ombrage ambiant", "Oclusión ambiental", "Umgebungsverdeckung", "Occlusione ambientale", "Oclusão ambiental", "Cieniowanie otoczenia", "Omgevingsocclusie", "Фоновое затенение", "アンビエント遮蔽", "주변광 차폐", "环境光遮蔽", "環境光遮蔽" } },
    { "Flou de mouvement", { "Motion blur", "Flou de mouvement", "Desenfoque de movimiento", "Bewegungsunschärfe", "Motion blur", "Desfoque de movimento", "Rozmycie ruchu", "Bewegingsonscherpte", "Размытие в движении", "モーションブラー", "모션 블러", "动态模糊", "動態模糊" } },
    { "Limite d’images", { "Frame rate limit", "Limite d’images", "Límite de FPS", "FPS-Limit", "Limite FPS", "Limite de FPS", "Limit klatek", "FPS-limiet", "Лимит FPS", "フレームレート上限", "프레임 제한", "帧率上限", "幀率上限" } },
    { "Synchronisation verticale", { "Vertical sync", "Synchronisation verticale", "Sincronización vertical", "Vertikale Synchronisation", "Sincronia verticale", "Sincronização vertical", "Synchronizacja pionowa", "Verticale synchronisatie", "Вертикальная синхронизация", "垂直同期 (V-Sync)", "수직 동기화", "垂直同步", "垂直同步" } },
    { "Technologie (F2)", { "Technology (F2)", "Technologie (F2)", "Tecnología (F2)", "Technologie (F2)", "Tecnologia (F2)", "Tecnologia (F2)", "Technologia (F2)", "Technologie (F2)", "Технология (F2)", "方式 (F2)", "기술 (F2)", "技术 (F2)", "技術 (F2)" } },
    { "Multiplicateur", { "Multiplier", "Multiplicateur", "Multiplicador", "Multiplikator", "Moltiplicatore", "Multiplicador", "Mnożnik", "Vermenigvuldiger", "Множитель", "倍率", "배율", "倍率", "倍率" } },

    // Audio / Controls / Game / Debug row labels
    { "Volume général", { "Master volume", "Volume général", "Volumen general", "Gesamtlautstärke", "Volume generale", "Volume geral", "Głośność główna", "Hoofdvolume", "Общая громкость", "マスター音量", "마스터 볼륨", "主音量", "主音量" } },
    { "Musique", { "Music", "Musique", "Música", "Musik", "Musica", "Música", "Muzyka", "Muziek", "Музыка", "音楽", "음악", "音乐", "音樂" } },
    { "Voix", { "Voice", "Voix", "Voces", "Stimmen", "Voci", "Vozes", "Głosy", "Stemmen", "Голоса", "ボイス", "음성", "语音", "語音" } },
    { "Périphérique de sortie", { "Output device", "Périphérique de sortie", "Dispositivo de salida", "Ausgabegerät", "Dispositivo di uscita", "Dispositivo de saída", "Urządzenie wyjściowe", "Uitvoerapparaat", "Устройство вывода", "出力デバイス", "출력 장치", "输出设备", "輸出裝置" } },
    { "Disposition des haut-parleurs", { "Speaker layout", "Disposition des haut-parleurs", "Disposición de altavoces", "Lautsprecheranordnung", "Disposizione altoparlanti", "Configuração de alto-falantes", "Układ głośników", "Luidsprekerindeling", "Конфигурация динамиков", "スピーカー構成", "스피커 구성", "扬声器布局", "揚聲器配置" } },
    { "Haut-parleur de la manette", { "Controller speaker", "Haut-parleur de la manette", "Altavoz del mando", "Controller-Lautsprecher", "Altoparlante controller", "Alto-falante do controle", "Głośnik kontrolera", "Controllerluidspreker", "Динамик геймпада", "コントローラースピーカー", "컨트롤러 스피커", "手柄扬声器", "手把揚聲器" } },
    { "Vitesse caméra", { "Camera speed", "Vitesse caméra", "Velocidad de cámara", "Kamerageschwindigkeit", "Velocità telecamera", "Velocidade da câmera", "Prędkość kamery", "Camerasnelheid", "Скорость камеры", "カメラ速度", "카메라 속도", "视角速度", "視角速度" } },
    { "Inverser l’axe vertical", { "Invert vertical axis", "Inverser l’axe vertical", "Invertir eje vertical", "Vertikale Achse umkehren", "Inverti asse verticale", "Inverter eixo vertical", "Odwróć oś pionową", "Verticale as omkeren", "Инверсия вертикальной оси", "上下反転", "상하 반전", "反转垂直视角", "反轉垂直視角" } },
    { "Zone morte stick gauche", { "Left stick dead zone", "Zone morte stick gauche", "Zona muerta stick izquierdo", "Totzone linker Stick", "Zona morta stick sinistro", "Zona morta analógico esq.", "Martwa strefa lewego drążka", "Dode zone linkerstick", "Мёртвая зона левого стика", "左スティックデッドゾーン", "왼쪽 스틱 데드존", "左摇杆死区", "左搖桿死區" } },
    { "Zone morte stick droit", { "Right stick dead zone", "Zone morte stick droit", "Zona muerta stick derecho", "Totzone rechter Stick", "Zona morta stick destro", "Zona morta analógico dir.", "Martwa strefa prawego drążka", "Dode zone rechterstick", "Мёртвая зона правого стика", "右スティックデッドゾーン", "오른쪽 스틱 데드존", "右摇杆死区", "右搖桿死區" } },
    { "Vibrations", { "Vibration", "Vibrations", "Vibración", "Vibration", "Vibrazione", "Vibração", "Wibracje", "Trillingen", "Вибрация", "振動", "진동", "震动", "震動" } },
    { "Gâchettes adaptatives", { "Adaptive triggers", "Gâchettes adaptatives", "Gatillos adaptativos", "Adaptive Trigger", "Grilletti adattivi", "Gatilhos adaptáveis", "Adaptacyjne spusty", "Adaptieve triggers", "Адаптивные триггеры", "アダプティブトリガー", "적응형 트리거", "自适应扳机", "自適應扳機" } },
    { "Sensibilité souris", { "Mouse sensitivity", "Sensibilité souris", "Sensibilidad del ratón", "Mausempfindlichkeit", "Sensibilità mouse", "Sensibilidade do mouse", "Czułość myszy", "Muisgevoeligheid", "Чувствительность мыши", "マウス感度", "마우스 감도", "鼠标灵敏度", "滑鼠靈敏度" } },
    { "Ouvrir ce menu", { "Open menu", "Ouvrir ce menu", "Abrir este menú", "Menü öffnen", "Apri menu", "Abrir menu", "Otwórz menu", "Menu openen", "Открыть меню", "メニューを開く", "메뉴 열기", "打开此菜单", "開啟此選單" } },
    { "Langue du menu", { "Menu language", "Langue du menu", "Idioma del menú", "Menüsprache", "Lingua del menu", "Idioma do menu", "Język menu", "Menutaal", "Язык меню", "メニュー言語", "메뉴 언어", "菜单语言", "選單語言" } },
    { "Taille du menu", { "Menu size", "Taille du menu", "Tamaño del menú", "Menügröße", "Dimensione menu", "Tamanho do menu", "Rozmiar menu", "Menugrootte", "Размер меню", "メニューサイズ", "메뉴 크기", "菜单大小", "選單大小" } },
    { "Menu compact", { "Compact menu", "Menu compact", "Menú compacto", "Kompaktes Menü", "Menu compatto", "Menu compacto", "Kompaktowe menu", "Compact menu", "Компактное меню", "コンパクトメニュー", "컴팩트 메뉴", "紧凑菜单", "精簡選單" } },
    { "Compteur fps", { "FPS counter", "Compteur fps", "Contador de FPS", "FPS-Zähler", "Contatore FPS", "Contador de FPS", "Licznik FPS", "FPS-teller", "Счётчик FPS", "FPSカウンター", "FPS 카운터", "帧率显示", "幀率顯示" } },
    { "Position du compteur", { "Counter position", "Position du compteur", "Posición del contador", "Zählerposition", "Posizione contatore", "Posição do contador", "Pozycja licznika", "Positie teller", "Позиция счётчика", "カウンター位置", "카운터 위치", "显示位置", "顯示位置" } },
    { "Redémarrer le jeu", { "Restart game", "Redémarrer le jeu", "Reiniciar el juego", "Spiel neu starten", "Riavvia gioco", "Reiniciar o jogo", "Uruchom ponownie", "Spel herstarten", "Перезапустить игру", "ゲームを再起動", "게임 재시작", "重启游戏", "重新啟動遊戲" } },
    { "Fermer le jeu", { "Quit game", "Fermer le jeu", "Salir del juego", "Spiel beenden", "Esci dal gioco", "Sair do jogo", "Zakończ grę", "Spel afsluiten", "Выйти из игры", "ゲームを終了", "게임 종료", "退出游戏", "結束遊戲" } },
    { "Overlay détaillé", { "Detailed overlay", "Overlay détaillé", "Overlay detallado", "Detailliertes Overlay", "Overlay dettagliato", "Overlay detalhado", "Szczegółowa nakładka", "Gedetailleerde overlay", "Подробный оверлей", "詳細オーバーレイ", "상세 오버레이", "详细叠加层", "詳細疊加層" } },
    { "Images par seconde", { "Frames per second", "Images par seconde", "Imágenes por segundo", "Bilder pro Sekunde", "Fotogrammi al secondo", "Quadros por segundo", "Klatki na sekundę", "Beelden per seconde", "Кадров в секунду", "フレーム/秒", "초당 프레임", "每秒帧数", "每秒幀數" } },
    { "Temps d’image", { "Frame time", "Temps d’image", "Tiempo de fotograma", "Framezeit", "Tempo fotogramma", "Tempo de quadro", "Czas klatki", "Frametijd", "Время кадра", "フレーム時間", "프레임 시간", "帧时间", "幀時間" } },
    { "1 % le plus lent", { "Slowest 1%", "1 % le plus lent", "1% más lento", "Langsamste 1%", "1% più lento", "1% mais lento", "Najwolniejsze 1%", "Traagste 1%", "1% самых медленных", "下位1%", "하위 1%", "1% 低帧", "1% 低幀" } },
    { "Taille de la fenêtre", { "Window size", "Taille de la fenêtre", "Tamaño de ventana", "Fenstergröße", "Dimensione finestra", "Tamanho da janela", "Rozmiar okna", "Venstergrootte", "Размер окна", "ウィンドウサイズ", "창 크기", "窗口大小", "視窗大小" } },
    { "Journal de performances", { "Performance log", "Journal de performances", "Registro de rendimiento", "Leistungsprotokoll", "Log prestazioni", "Registro de desempenho", "Dziennik wydajności", "Prestatielogboek", "Журнал производительности", "パフォーマンスログ", "성능 로그", "性能日志", "效能日誌" } },
    { "Attente active des cœurs", { "Core spin-wait", "Attente active des cœurs", "Espera activa de núcleos", "Kern-Spin-Wait", "Attesa attiva core", "Espera ativa de núcleos", "Aktywne czekanie rdzeni", "Core spin-wait", "Активное ожидание ядер", "コアスピン待機", "코어 스핀 대기", "核心自旋等待", "核心自旋等待" } },
    { "Pages GPU 4 Kio", { "4 KiB GPU pages", "Pages GPU 4 Kio", "Páginas GPU 4 KiB", "4-KiB-GPU-Seiten", "Pagine GPU 4 KiB", "Páginas GPU 4 KiB", "Strony GPU 4 KiB", "4 KiB GPU-pagina's", "Страницы GPU 4 КиБ", "4 KiB GPUページ", "4 KiB GPU 페이지", "4 KiB GPU 页", "4 KiB GPU 頁" } },

    // Values & choices
    { "Bas", { "Low", "Bas", "Bajo", "Niedrig", "Basso", "Baixo", "Niskie", "Laag", "Низкое", "低", "낮음", "低", "低" } },
    { "Moyen", { "Medium", "Moyen", "Medio", "Mittel", "Medio", "Médio", "Średnie", "Gemiddeld", "Среднее", "中", "중간", "中", "中" } },
    { "Élevé", { "High", "Élevé", "Alto", "Hoch", "Alto", "Alto", "Wysokie", "Hoog", "Высокое", "高", "높음", "高", "高" } },
    { "Personnalisé", { "Custom", "Personnalisé", "Personalizado", "Benutzerdefiniert", "Personalizzato", "Personalizado", "Własne", "Aangepast", "Свои", "カスタム", "사용자 지정", "自定义", "自訂" } },
    { "Automatique", { "Automatic", "Automatique", "Automático", "Automatisch", "Automatico", "Automático", "Automatycznie", "Automatisch", "Авто", "自動", "자동", "自动", "自動" } },
    { "Plein écran sans bordure", { "Borderless fullscreen", "Plein écran sans bordure", "Pantalla completa sin bordes", "Randloser Vollbildmodus", "Schermo intero senza bordi", "Tela cheia sem bordas", "Pełny ekran bez ramek", "Randloos volledig scherm", "Без рамки", "ボーダレス全画面", "테두리 없는 전체 화면", "无边框全屏", "無邊框全螢幕" } },
    { "Fenêtré", { "Windowed", "Fenêtré", "Ventana", "Fenster", "Finestra", "Janela", "W oknie", "Venster", "В окне", "ウィンドウ", "창 모드", "窗口", "視窗" } },
    { "Natif (TAA)", { "Native (TAA)", "Natif (TAA)", "Nativo (TAA)", "Nativ (TAA)", "Nativo (TAA)", "Nativo (TAA)", "Natywny (TAA)", "Natief (TAA)", "Нативный (TAA)", "ネイティブ (TAA)", "네이티브 (TAA)", "原生 (TAA)", "原生 (TAA)" } },
    { "Qualité", { "Quality", "Qualité", "Calidad", "Qualität", "Qualità", "Qualidade", "Jakość", "Kwaliteit", "Качество", "クオリティ", "품질", "质量", "品質" } },
    { "Équilibré", { "Balanced", "Équilibré", "Equilibrado", "Ausgeglichen", "Bilanciato", "Equilibrado", "Zrównoważony", "Gebalanceerd", "Баланс", "バランス", "균형", "平衡", "平衡" } },
    { "Ultra qualité", { "Ultra quality", "Ultra qualité", "Ultra calidad", "Ultra-Qualität", "Ultra qualità", "Ultra qualidade", "Ultra jakość", "Ultra kwaliteit", "Ультра качество", "ウルトラクオリティ", "울트라 품질", "超高质量", "超高品質" } },
    { "Ultra performance", { "Ultra performance", "Ultra performance", "Ultra rendimiento", "Ultra-Leistung", "Ultra prestazioni", "Ultra desempenho", "Ultra wydajność", "Ultra prestaties", "Ультра производительность", "ウルトラパフォーマンス", "울트라 성능", "超级性能", "超級效能" } },
    { "DLAA (natif)", { "DLAA (native)", "DLAA (natif)", "DLAA (nativo)", "DLAA (nativ)", "DLAA (nativo)", "DLAA (nativo)", "DLAA (natywny)", "DLAA (natief)", "DLAA (натив)", "DLAA (ネイティブ)", "DLAA (네이티브)", "DLAA (原生)", "DLAA (原生)" } },
    { "FSR AA natif", { "FSR Native AA", "FSR AA natif", "FSR AA nativo", "FSR Nativ-AA", "FSR AA nativo", "FSR AA nativo", "FSR natywne AA", "FSR Native AA", "FSR Нативное AA", "FSRネイティブAA", "FSR 네이티브 AA", "FSR 原生抗锯齿", "FSR 原生反鋸齒" } },
    { "Recommandé", { "Recommended", "Recommandé", "Recomendado", "Empfohlen", "Consigliato", "Recomendado", "Zalecany", "Aanbevolen", "Рекомендуется", "推奨", "권장", "推荐", "推薦" } },
    { "Désactivé", { "Off", "Désactivé", "Desactivado", "Aus", "Disattivato", "Desativado", "Wył.", "Uit", "Выкл.", "オフ", "끄기", "关", "關" } },
    { "Désactivée", { "Off", "Désactivée", "Desactivada", "Aus", "Disattivata", "Desativada", "Wył.", "Uit", "Выкл.", "オフ", "끄기", "关", "關" } },
    { "Adaptatif", { "Adaptive", "Adaptatif", "Adaptativo", "Adaptiv", "Adattivo", "Adaptativo", "Adaptacyjny", "Adaptief", "Адаптивный", "可変", "가변", "自适应", "自適應" } },
    { "Très nette", { "Very sharp", "Très nette", "Muy nítida", "Sehr scharf", "Molto nitida", "Muito nítida", "Bardzo ostre", "Zeer scherp", "Очень чёткие", "非常にシャープ", "매우 선명", "非常清晰", "非常清晰" } },
    { "Nette", { "Sharp", "Nette", "Nítida", "Scharf", "Nitida", "Nítida", "Ostre", "Scherp", "Чёткие", "シャープ", "선명", "清晰", "清晰" } },
    { "Douce", { "Soft", "Douce", "Suave", "Weich", "Morbida", "Suave", "Miękkie", "Zacht", "Мягкие", "ソフト", "부드러움", "柔和", "柔和" } },
    { "Très douce", { "Very soft", "Très douce", "Muy suave", "Sehr weich", "Molto morbida", "Muito suave", "Bardzo miękkie", "Zeer zacht", "Очень мягкие", "非常にソフト", "매우 부드러움", "非常柔和", "非常柔和" } },
    { "Max (PS5)", { "Max (PS5)", "Max (PS5)", "Máx. (PS5)", "Max (PS5)", "Max (PS5)", "Máx. (PS5)", "Maks. (PS5)", "Max (PS5)", "Макс. (PS5)", "最大 (PS5)", "최대 (PS5)", "最高 (PS5)", "最高 (PS5)" } },
    { "Haute (8 Go)", { "High (8 GB)", "Haute (8 Go)", "Alta (8 GB)", "Hoch (8 GB)", "Alta (8 GB)", "Alta (8 GB)", "Wysokie (8 GB)", "Hoog (8 GB)", "Высокое (8 ГБ)", "高 (8 GB)", "높음 (8 GB)", "高 (8 GB)", "高 (8 GB)" } },
    { "Moyenne (6 Go)", { "Medium (6 GB)", "Moyenne (6 Go)", "Media (6 GB)", "Mittel (6 GB)", "Media (6 GB)", "Média (6 GB)", "Średnie (6 GB)", "Gemiddeld (6 GB)", "Среднее (6 ГБ)", "中 (6 GB)", "중간 (6 GB)", "中 (6 GB)", "中 (6 GB)" } },
    { "Basse (4 Go)", { "Low (4 GB)", "Basse (4 Go)", "Baja (4 GB)", "Niedrig (4 GB)", "Bassa (4 GB)", "Baixa (4 GB)", "Niskie (4 GB)", "Laag (4 GB)", "Низкое (4 ГБ)", "低 (4 GB)", "낮음 (4 GB)", "低 (4 GB)", "低 (4 GB)" } },
    { "Cinématique", { "Cinematic", "Cinématique", "Cinemático", "Kino", "Cinematografica", "Cinematográfico", "Kinowy", "Filmisch", "Кино", "シネマティック", "시네마틱", "电影", "電影" } },
    { "Illimitée", { "Unlimited", "Illimitée", "Sin límite", "Unbegrenzt", "Illimitato", "Ilimitado", "Bez limitu", "Onbeperkt", "Без лимита", "無制限", "제한 없음", "无限制", "無限制" } },
    { "Sans déchirure (Mailbox)", { "No tearing (Mailbox)", "Sans déchirure (Mailbox)", "Sin tearing (Mailbox)", "Kein Tearing (Mailbox)", "Senza tearing (Mailbox)", "Sem tearing (Mailbox)", "Bez rozrywania (Mailbox)", "Geen tearing (Mailbox)", "Без разрывов (Mailbox)", "ティアリングなし (Mailbox)", "티어링 없음 (Mailbox)", "无撕裂 (Mailbox)", "無撕裂 (Mailbox)" } },
    { "Désactivé (Immediate)", { "Off (Immediate)", "Désactivé (Immediate)", "Desactivado (Immediate)", "Aus (Immediate)", "Disattivato (Immediate)", "Desativado (Immediate)", "Wył. (Immediate)", "Uit (Immediate)", "Выкл. (Immediate)", "オフ (Immediate)", "끄기 (Immediate)", "关 (Immediate)", "關 (Immediate)" } },
    { "Petite", { "Small", "Petite", "Pequeño", "Klein", "Piccolo", "Pequeno", "Mały", "Klein", "Маленький", "小", "작게", "小", "小" } },
    { "Moyenne", { "Medium", "Moyenne", "Mediano", "Mittel", "Medio", "Médio", "Średni", "Gemiddeld", "Средний", "中", "보통", "中", "中" } },
    { "Grande", { "Large", "Grande", "Grande", "Groß", "Grande", "Grande", "Duży", "Groot", "Большой", "大", "크게", "大", "大" } },
    { "Caché", { "Hidden", "Caché", "Oculto", "Ausgeblendet", "Nascosto", "Oculto", "Ukryty", "Verborgen", "Скрыт", "非表示", "숨김", "隐藏", "隱藏" } },
    { "Fps seuls", { "FPS only", "Fps seuls", "Solo FPS", "Nur FPS", "Solo FPS", "Apenas FPS", "Tylko FPS", "Alleen FPS", "Только FPS", "FPSのみ", "FPS만", "仅帧率", "僅幀率" } },
    { "Fps + temps d’image", { "FPS + frame time", "Fps + temps d’image", "FPS + tiempo", "FPS + Framezeit", "FPS + tempo", "FPS + tempo", "FPS + czas klatki", "FPS + frametijd", "FPS + время кадра", "FPS + フレーム時間", "FPS + 프레임 시간", "帧率 + 帧时间", "幀率 + 幀時間" } },
    { "Graphique", { "Graph", "Graphique", "Gráfico", "Diagramm", "Grafico", "Gráfico", "Wykres", "Grafiek", "График", "グラフ", "그래프", "曲线图", "曲線圖" } },
    { "Complet", { "Full", "Complet", "Completo", "Vollständig", "Completo", "Completo", "Pełny", "Volledig", "Полный", "詳細", "전체", "完整", "完整" } },
    { "En haut à gauche", { "Top left", "En haut à gauche", "Arriba izquierda", "Oben links", "In alto a sinistra", "Superior esquerdo", "Lewy górny", "Linksboven", "Вверху слева", "左上", "왼쪽 상단", "左上角", "左上角" } },
    { "En haut à droite", { "Top right", "En haut à droite", "Arriba derecha", "Oben rechts", "In alto a destra", "Superior direito", "Prawy górny", "Rechtsboven", "Вверху справа", "右上", "오른쪽 상단", "右上角", "右上角" } },
    { "En bas à gauche", { "Bottom left", "En bas à gauche", "Abajo izquierda", "Unten links", "In basso a sinistra", "Inferior esquerdo", "Lewy dolny", "Linksonder", "Внизу слева", "左下", "왼쪽 하단", "左下角", "左下角" } },
    { "En bas à droite", { "Bottom right", "En bas à droite", "Abajo derecha", "Unten rechts", "In basso a destra", "Inferior direito", "Prawy dolny", "Rechtsonder", "Внизу справа", "右下", "오른쪽 하단", "右下角", "右下角" } },
    { "Inser", { "Insert", "Inser", "Insert", "Einfg", "Ins", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert" } },
    { "Par défaut du jeu", { "Game default", "Par défaut du jeu", "Predeterminado", "Spielstandard", "Predefinito gioco", "Padrão do jogo", "Domyślne gry", "Spelstandaard", "По умолчанию", "ゲーム既定", "게임 기본값", "游戏默认", "遊戲預設" } },
    { "Stéréo (AudioOut2)", { "Stereo (AudioOut2)", "Stéréo (AudioOut2)", "Estéreo (AudioOut2)", "Stereo (AudioOut2)", "Stereo (AudioOut2)", "Estéreo (AudioOut2)", "Stereo (AudioOut2)", "Stereo (AudioOut2)", "Стерео (AudioOut2)", "ステレオ (AudioOut2)", "스테레오 (AudioOut2)", "立体声 (AudioOut2)", "立體聲 (AudioOut2)" } },

    // Bottom bar & Session actions
    { "Choisir", { "Select", "Choisir", "Seleccionar", "Auswählen", "Seleziona", "Selecionar", "Wybierz", "Selecteren", "Выбор", "選択", "선택", "选择", "選擇" } },
    { "Changer", { "Change", "Changer", "Cambiar", "Ändern", "Cambia", "Alterar", "Zmień", "Wijzigen", "Изменить", "変更", "변경", "更改", "變更" } },
    { "Onglets", { "Tabs", "Onglets", "Pestañas", "Tabs", "Schede", "Abas", "Karty", "Tabbladen", "Вкладки", "タブ", "탭", "标签页", "分頁" } },
    { "Fermer", { "Close", "Fermer", "Cerrar", "Schließen", "Chiudi", "Fechar", "Zamknij", "Sluiten", "Закрыть", "閉じる", "닫기", "关闭", "關閉" } },
    { "Redémarrer", { "Restart", "Redémarrer", "Reiniciar", "Neustarten", "Riavvia", "Reiniciar", "Restart", "Herstarten", "Перезапуск", "再起動", "재시작", "重启", "重啟" } },
    { "Quitter", { "Quit", "Quitter", "Salir", "Beenden", "Esci", "Sair", "Wyjdź", "Afsluiten", "Выход", "終了", "종료", "退出", "結束" } },
    { "Confirmer ?", { "Confirm?", "Confirmer ?", "¿Confirmar?", "Bestätigen?", "Confermare?", "Confirmar?", "Potwierdzić?", "Bevestigen?", "Подтвердить?", "確認しますか？", "확인하시겠습니까?", "确认？", "確認？" } },
    { "Échap", { "Esc", "Échap", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc" } },
    { "Entrée", { "Enter", "Entrée", "Intro", "Eingabe", "Invio", "Enter", "Enter", "Enter", "Enter", "Enter", "Enter", "回车", "Enter" } },
    { "redémarrage", { "restart", "redémarrage", "reinicio", "Neustart", "riavvio", "reinício", "restart", "herstart", "перезапуск", "再起動", "재시작", "需重启", "需重啟" } },
    { "Go", { "GB", "Go", "GB", "GB", "GB", "GB", "GB", "GB", "ГБ", "GB", "GB", "GB", "GB" } },
    { "en pause", { "paused", "en pause", "en pausa", "pausiert", "in pausa", "pausado", "wstrzymane", "gepauzeerd", "пауза", "一時停止", "일시 중지", "已暂停", "已暫停" } },
    { "Rien encore dans cet onglet.", { "Nothing in this tab yet.", "Rien encore dans cet onglet.", "Nada en esta pestaña todavía.", "Noch nichts in diesem Tab.", "Ancora nulla in questa scheda.", "Nada nesta aba ainda.", "Nic jeszcze w tej zakładce.", "Nog niets op dit tabblad.", "На этой вкладке пока пусто.", "このタブにはまだ項目がありません。", "이 탭에는 아직 항목이 없습니다.", "此标签页暂无内容。", "此分頁尚無內容。" } },
    // [touches-f1]
    { "Avancer", { "Move forward", "Avancer", "Avanzar", "Vorwärts", "Avanti", "Avançar", "Move forward", "Move forward", "Вперёд", "前進", "Move forward", "前进", "Move forward" } },
    { "Reculer", { "Move back", "Reculer", "Retroceder", "Rückwärts", "Indietro", "Recuar", "Move back", "Move back", "Назад", "後退", "Move back", "后退", "Move back" } },
    { "Aller à gauche", { "Move left", "Aller à gauche", "Ir a la izquierda", "Nach links", "A sinistra", "Ir para a esquerda", "Move left", "Move left", "Влево", "左へ移動", "Move left", "向左", "Move left" } },
    { "Aller à droite", { "Move right", "Aller à droite", "Ir a la derecha", "Nach rechts", "A destra", "Ir para a direita", "Move right", "Move right", "Вправо", "右へ移動", "Move right", "向右", "Move right" } },
    { "Agir, valider", { "Interact, confirm", "Agir, valider", "Actuar, confirmar", "Interagieren, bestätigen", "Agire, confermare", "Agir, confirmar", "Interact, confirm", "Interact, confirm", "Действие, подтвердить", "調べる・決定", "Interact, confirm", "互动、确认", "Interact, confirm" } },
    { "Rouler, courir, retour", { "Roll, run, back", "Rouler, courir, retour", "Rodar, correr, volver", "Rollen, rennen, zurück", "Rotolare, correre, indietro", "Rolar, correr, voltar", "Roll, run, back", "Roll, run, back", "Перекат, бег, назад", "ローリング・走る・戻る", "Roll, run, back", "翻滚、奔跑、返回", "Roll, run, back" } },
    { "Attaque", { "Attack", "Attaque", "Ataque", "Angriff", "Attacco", "Ataque", "Attack", "Attack", "Атака", "攻撃", "Attack", "攻击", "Attack" } },
    { "Attaque forte", { "Strong attack", "Attaque forte", "Ataque fuerte", "Starker Angriff", "Attacco forte", "Ataque forte", "Strong attack", "Strong attack", "Сильная атака", "強攻撃", "Strong attack", "强攻击", "Strong attack" } },
    { "Garde", { "Guard", "Garde", "Guardia", "Blocken", "Guardia", "Guarda", "Guard", "Guard", "Блок", "ガード", "Guard", "防御", "Guard" } },
    { "Parade, main gauche", { "Parry, left hand", "Parade, main gauche", "Parada, mano izquierda", "Parieren, linke Hand", "Parata, mano sinistra", "Aparar, mão esquerda", "Parry, left hand", "Parry, left hand", "Парирование, левая рука", "パリィ・左手", "Parry, left hand", "弹反、左手", "Parry, left hand" } },
    { "Utiliser l’objet", { "Use item", "Utiliser l’objet", "Usar objeto", "Gegenstand benutzen", "Usare l’oggetto", "Usar item", "Use item", "Use item", "Использовать предмет", "アイテム使用", "Use item", "使用道具", "Use item" } },
    { "Arme à deux mains", { "Two-hand weapon", "Arme à deux mains", "Arma a dos manos", "Waffe beidhändig", "Arma a due mani", "Arma com duas mãos", "Two-hand weapon", "Two-hand weapon", "Оружие двумя руками", "両手持ち", "Two-hand weapon", "双手持武器", "Two-hand weapon" } },
    { "Verrouiller la cible", { "Lock on", "Verrouiller la cible", "Fijar objetivo", "Ziel erfassen", "Aggancia bersaglio", "Travar no alvo", "Lock on", "Lock on", "Захват цели", "ロックオン", "Lock on", "锁定目标", "Lock on" } },
    { "Bouton L3", { "L3 button", "Bouton L3", "Botón L3", "L3-Taste", "Tasto L3", "Botão L3", "L3 button", "L3 button", "Кнопка L3", "L3ボタン", "L3 button", "L3 键", "L3 button" } },
    { "Sort suivant", { "Next spell", "Sort suivant", "Hechizo siguiente", "Nächster Zauber", "Magia successiva", "Próxima magia", "Next spell", "Next spell", "Следующее заклинание", "次の魔法", "Next spell", "下一个法术", "Next spell" } },
    { "Objet suivant", { "Next item", "Objet suivant", "Objeto siguiente", "Nächster Gegenstand", "Oggetto successivo", "Próximo item", "Next item", "Next item", "Следующий предмет", "次のアイテム", "Next item", "下一个道具", "Next item" } },
    { "Arme de gauche", { "Left weapon", "Arme de gauche", "Arma izquierda", "Linke Waffe", "Arma sinistra", "Arma esquerda", "Left weapon", "Left weapon", "Левое оружие", "左武器", "Left weapon", "左手武器", "Left weapon" } },
    { "Arme de droite", { "Right weapon", "Arme de droite", "Arma derecha", "Rechte Waffe", "Arma destra", "Arma direita", "Right weapon", "Right weapon", "Правое оружие", "右武器", "Right weapon", "右手武器", "Right weapon" } },
    { "Menu", { "Menu", "Menu", "Menú", "Menü", "Menu", "Menu", "Menu", "Menu", "Меню", "メニュー", "Menu", "菜单", "Menu" } },
    { "Pavé tactile, gauche", { "Touchpad, left", "Pavé tactile, gauche", "Panel táctil, izquierda", "Touchpad, links", "Touchpad, sinistra", "Touchpad, esquerda", "Touchpad, left", "Touchpad, left", "Сенсорная панель, слева", "タッチパッド左", "Touchpad, left", "触摸板左侧", "Touchpad, left" } },
    { "Pavé tactile, droite", { "Touchpad, right", "Pavé tactile, droite", "Panel táctil, derecha", "Touchpad, rechts", "Touchpad, destra", "Touchpad, direita", "Touchpad, right", "Touchpad, right", "Сенсорная панель, справа", "タッチパッド右", "Touchpad, right", "触摸板右侧", "Touchpad, right" } },
    { "Caméra à la souris", { "Mouse camera", "Caméra à la souris", "Cámara con el ratón", "Mauskamera", "Telecamera col mouse", "Câmara com o rato", "Mouse camera", "Mouse camera", "Камера мышью", "マウスカメラ", "Mouse camera", "鼠标镜头", "Mouse camera" } },
    { "Clic gauche", { "Left click", "Clic gauche", "Clic izquierdo", "Linksklick", "Clic sinistro", "Clique esquerdo", "Left click", "Left click", "Левый клик", "左クリック", "Left click", "左键", "Left click" } },
    { "Clic droit", { "Right click", "Clic droit", "Clic derecho", "Rechtsklick", "Clic destro", "Clique direito", "Right click", "Right click", "Правый клик", "右クリック", "Right click", "右键", "Right click" } },
    { "Clic molette", { "Middle click", "Clic molette", "Clic central", "Mittelklick", "Clic centrale", "Clique do meio", "Middle click", "Middle click", "Клик колесом", "中クリック", "Middle click", "中键", "Middle click" } },
    { "Souris 4", { "Mouse 4", "Souris 4", "Ratón 4", "Maus 4", "Mouse 4", "Rato 4", "Mouse 4", "Mouse 4", "Мышь 4", "マウス4", "Mouse 4", "鼠标 4", "Mouse 4" } },
    { "Souris 5", { "Mouse 5", "Souris 5", "Ratón 5", "Maus 5", "Mouse 5", "Rato 5", "Mouse 5", "Mouse 5", "Мышь 5", "マウス5", "Mouse 5", "鼠标 5", "Mouse 5" } },
    { "Molette haut", { "Wheel up", "Molette haut", "Rueda arriba", "Rad hoch", "Rotella su", "Roda para cima", "Wheel up", "Wheel up", "Колесо вверх", "ホイール上", "Wheel up", "滚轮上", "Wheel up" } },
    { "Molette bas", { "Wheel down", "Molette bas", "Rueda abajo", "Rad runter", "Rotella giù", "Roda para baixo", "Wheel down", "Wheel down", "Колесо вниз", "ホイール下", "Wheel down", "滚轮下", "Wheel down" } },
    { "Touches d’origine", { "Default keys", "Touches d’origine", "Teclas originales", "Standardtasten", "Tasti originali", "Teclas originais", "Default keys", "Default keys", "Клавиши по умолчанию", "初期設定に戻す", "Default keys", "默认按键", "Default keys" } },
    { "Cette touche sert déjà à : {x}. Change celle-là d’abord.", { "This key is already used for: {x}. Change that one first.", "Cette touche sert déjà à : {x}. Change celle-là d’abord.", "Esta tecla ya se usa para: {x}. Cambia esa primero.", "Diese Taste wird schon benutzt für: {x}. Ändere zuerst diese.", "Questo tasto serve già per: {x}. Cambia prima quello.", "Esta tecla já é usada para: {x}. Mude aquela primeiro.", "This key is already used for: {x}. Change that one first.", "This key is already used for: {x}. Change that one first.", "Эта клавиша уже занята: {x}. Сначала измените её там.", "このキーは「{x}」で使われています。先にそちらを変更してください。", "This key is already used for: {x}. Change that one first.", "此按键已用于：{x}。请先更改那一项。", "This key is already used for: {x}. Change that one first." } },
    { "Les touches F1 à F12 servent à Archstone.", { "F1 to F12 are used by Archstone.", "Les touches F1 à F12 servent à Archstone.", "Las teclas F1 a F12 las usa Archstone.", "F1 bis F12 werden von Archstone benutzt.", "I tasti da F1 a F12 servono ad Archstone.", "As teclas F1 a F12 são usadas pelo Archstone.", "F1 to F12 are used by Archstone.", "F1 to F12 are used by Archstone.", "Клавиши F1–F12 использует Archstone.", "F1〜F12はArchstoneが使用します。", "F1 to F12 are used by Archstone.", "F1 至 F12 由 Archstone 使用。", "F1 to F12 are used by Archstone." } },
    { "Cette touche ne peut pas être utilisée.", { "This key cannot be used.", "Cette touche ne peut pas être utilisée.", "Esta tecla no se puede usar.", "Diese Taste kann nicht benutzt werden.", "Questo tasto non può essere usato.", "Esta tecla não pode ser usada.", "This key cannot be used.", "This key cannot be used.", "Эту клавишу нельзя использовать.", "このキーは使用できません。", "This key cannot be used.", "此按键无法使用。", "This key cannot be used." } },
    { "Touches à régler", { "Keys to set", "Touches à régler", "Teclas a configurar", "Tasten einstellen", "Tasti da impostare", "Teclas a definir", "Klawisze do ustawienia", "Toetsen instellen", "Настройка кнопок", "ボタン設定", "버튼 설정", "按键设置", "按鍵設定" } },
    { "Appareil", { "Device", "Appareil", "Dispositivo", "Gerät", "Dispositivo", "Dispositivo", "Urządzenie", "Apparaat", "Устройство", "デバイス", "장치", "设备", "裝置" } },
    { "Choisis ce que tu veux régler. La manette et le clavier restent utilisables en même temps.", { "Choose what to set. The controller and the keyboard both stay usable.", "Choisis ce que tu veux régler. La manette et le clavier restent utilisables en même temps.", "Elige qué quieres configurar. El mando y el teclado siguen funcionando a la vez.", "Wähle, was du einstellen willst. Controller und Tastatur bleiben beide nutzbar.", "Scegli cosa impostare. Controller e tastiera restano entrambi utilizzabili.", "Escolhe o que queres definir. O comando e o teclado continuam ambos a funcionar.", "Wybierz, co chcesz ustawić. Kontroler i klawiatura działają jednocześnie.", "Kies wat je wilt instellen. Controller en toetsenbord blijven allebei werken.", "Выбери, что настроить. Геймпад и клавиатура работают одновременно.", "設定するものを選んでください。コントローラーとキーボードは同時に使えます。", "설정할 장치를 선택하세요. 컨트롤러와 키보드를 함께 쓸 수 있습니다.", "选择要设置的设备。手柄和键盘可以同时使用。", "選擇要設定的裝置。手把和鍵盤可以同時使用。" } },
    { "Combat", { "Combat", "Combat", "Combate", "Kampf", "Combattimento", "Combate", "Walka", "Gevecht", "Бой", "戦闘", "전투", "战斗", "戰鬥" } },
    { "Actions", { "Actions", "Actions", "Acciones", "Aktionen", "Azioni", "Ações", "Akcje", "Acties", "Действия", "アクション", "행동", "动作", "動作" } },
    { "Déplacements", { "Movement", "Déplacements", "Movimiento", "Bewegung", "Movimento", "Movimento", "Ruch", "Beweging", "Движение", "移動", "이동", "移动", "移動" } },
    { "Appuie…", { "Press…", "Appuie…", "Pulsa…", "Drücken…", "Premi…", "Prime…", "Naciśnij…", "Druk…", "Нажми…", "押す…", "누르기…", "请按…", "請按…" } },
    { "Rétablir", { "Reset", "Rétablir", "Restablecer", "Zurücksetzen", "Ripristina", "Repor", "Przywróć", "Herstellen", "Сбросить", "リセット", "초기화", "重置", "重設" } },
    { "Remet les touches d’origine de l’appareil choisi. Appuie 2 fois pour confirmer.", { "Puts back the default keys of the chosen device. Press twice to confirm.", "Remet les touches d’origine de l’appareil choisi. Appuie 2 fois pour confirmer.", "Restablece las teclas originales del dispositivo elegido. Pulsa 2 veces para confirmar.", "Stellt die Standardtasten des gewählten Geräts wieder her. Zum Bestätigen 2-mal drücken.", "Ripristina i tasti predefiniti del dispositivo scelto. Premi 2 volte per confermare.", "Repõe as teclas originais do dispositivo escolhido. Prime 2 vezes para confirmar.", "Przywraca domyślne klawisze wybranego urządzenia. Naciśnij 2 razy, aby potwierdzić.", "Zet de standaardtoetsen van het gekozen apparaat terug. Druk 2 keer om te bevestigen.", "Возвращает стандартные кнопки выбранного устройства. Нажми 2 раза для подтверждения.", "選んだデバイスのボタンを初期設定に戻します。2回押すと確定します。", "선택한 장치의 기본 버튼으로 되돌립니다. 두 번 누르면 확인됩니다.", "恢复所选设备的默认按键。按两次确认。", "恢復所選裝置的預設按鍵。按兩次確認。" } },
    { "Valide ou clique, puis appuie sur la touche, le bouton de souris ou tourne la molette. Agit tout de suite.", { "Confirm or click, then press the key or mouse button, or turn the wheel. Applies right away.", "Valide ou clique, puis appuie sur la touche, le bouton de souris ou tourne la molette. Agit tout de suite.", "Confirma o haz clic y pulsa la tecla o el botón del ratón, o gira la rueda. Se aplica al momento.", "Bestätigen oder klicken, dann Taste oder Maustaste drücken oder das Rad drehen. Wirkt sofort.", "Conferma o fai clic, poi premi il tasto o il pulsante del mouse, o gira la rotella. Effetto immediato.", "Confirma ou clica e prime a tecla ou o botão do rato, ou roda a roda. Aplica-se de imediato.", "Zatwierdź lub kliknij, potem naciśnij klawisz lub przycisk myszy albo obróć kółko. Działa od razu.", "Bevestig of klik en druk op de toets of muisknop, of draai aan het wiel. Werkt meteen.", "Подтверди или щёлкни, затем нажми клавишу или кнопку мыши либо поверни колесо. Действует сразу.", "決定またはクリックしてから、キーかマウスボタンを押すか、ホイールを回してください。すぐに反映されます。", "확인 또는 클릭한 뒤 키나 마우스 버튼을 누르거나 휠을 돌리세요. 바로 적용됩니다.", "确认或点击，然后按下按键、鼠标键或滚动滚轮。立即生效。", "確認或點擊，然後按下按鍵、滑鼠鍵或滾動滾輪。立即生效。" } },
    { "Valide ou clique, puis appuie sur le bouton de ta manette. Agit tout de suite.", { "Confirm or click, then press the button on your controller. Applies right away.", "Valide ou clique, puis appuie sur le bouton de ta manette. Agit tout de suite.", "Confirma o haz clic y pulsa el botón de tu mando. Se aplica al momento.", "Bestätigen oder klicken, dann die Taste am Controller drücken. Wirkt sofort.", "Conferma o fai clic, poi premi il pulsante del controller. Effetto immediato.", "Confirma ou clica e prime o botão do comando. Aplica-se de imediato.", "Zatwierdź lub kliknij, potem naciśnij przycisk kontrolera. Działa od razu.", "Bevestig of klik en druk op de knop van je controller. Werkt meteen.", "Подтверди или щёлкни, затем нажми кнопку на геймпаде. Действует сразу.", "決定またはクリックしてから、コントローラーのボタンを押してください。すぐに反映されます。", "확인 또는 클릭한 뒤 컨트롤러 버튼을 누르세요. 바로 적용됩니다.", "确认或点击，然后按下手柄按键。立即生效。", "確認或點擊，然後按下手把按鍵。立即生效。" } },
    { "Appuie sur une touche, un bouton de souris ou la molette. Échap annule.", { "Press a key, a mouse button or the wheel. Esc cancels.", "Appuie sur une touche, un bouton de souris ou la molette. Échap annule.", "Pulsa una tecla, un botón del ratón o la rueda. Esc cancela.", "Drücke eine Taste, eine Maustaste oder das Rad. Esc bricht ab.", "Premi un tasto, un pulsante del mouse o la rotella. Esc annulla.", "Prime uma tecla, um botão do rato ou a roda. Esc cancela.", "Naciśnij klawisz, przycisk myszy lub kółko. Esc anuluje.", "Druk op een toets, een muisknop of het wiel. Esc annuleert.", "Нажми клавишу, кнопку мыши или колесо. Esc отменяет.", "キー、マウスボタン、またはホイールを操作してください。Escでキャンセル。", "키, 마우스 버튼 또는 휠을 누르세요. Esc로 취소합니다.", "按下按键、鼠标键或滚轮。Esc 取消。", "按下按鍵、滑鼠鍵或滾輪。Esc 取消。" } },
    { "Appuie sur un bouton de ta manette. Options (Menu) ou Échap annule.", { "Press a button on your controller. Options (Menu) or Esc cancels.", "Appuie sur un bouton de ta manette. Options (Menu) ou Échap annule.", "Pulsa un botón de tu mando. Options (Menú) o Esc cancela.", "Drücke eine Taste am Controller. Options (Menü) oder Esc bricht ab.", "Premi un pulsante del controller. Options (Menu) o Esc annulla.", "Prime um botão do comando. Options (Menu) ou Esc cancela.", "Naciśnij przycisk kontrolera. Options (Menu) lub Esc anuluje.", "Druk op een knop van je controller. Options (Menu) of Esc annuleert.", "Нажми кнопку на геймпаде. Options (Меню) или Esc отменяет.", "コントローラーのボタンを押してください。Options（メニュー）またはEscでキャンセル。", "컨트롤러 버튼을 누르세요. Options(메뉴) 또는 Esc로 취소합니다.", "按下手柄按键。Options（菜单）或 Esc 取消。", "按下手把按鍵。Options（選單）或 Esc 取消。" } },
    { "{t} sert déjà à : {x}. Appuie encore dessus pour échanger, ou choisis-en une autre.", { "{t} is already used for: {x}. Press it again to swap, or choose another one.", "{t} sert déjà à : {x}. Appuie encore dessus pour échanger, ou choisis-en une autre.", "{t} ya se usa para: {x}. Púlsala otra vez para intercambiar, o elige otra.", "{t} wird schon benutzt für: {x}. Zum Tauschen nochmal drücken oder eine andere wählen.", "{t} è già usato per: {x}. Premi di nuovo per scambiare, o scegline un altro.", "{t} já é usado para: {x}. Prime outra vez para trocar, ou escolhe outro.", "{t} jest już używany do: {x}. Naciśnij ponownie, aby zamienić, albo wybierz inny.", "{t} wordt al gebruikt voor: {x}. Druk nogmaals om te wisselen, of kies een andere.", "{t} уже используется для: {x}. Нажми ещё раз, чтобы поменять местами, или выбери другую.", "{t}はすでに「{x}」で使われています。もう一度押すと入れ替え、別のボタンも選べます。", "{t}은(는) 이미 {x}에 쓰입니다. 다시 누르면 교체하고, 다른 것을 골라도 됩니다.", "{t} 已用于：{x}。再按一次即可交换，或选择其他按键。", "{t} 已用於：{x}。再按一次即可交換，或選擇其他按鍵。" } },
    { "{t} sert déjà à : {x}. Appuie encore dessus pour la lui prendre, ou choisis-en une autre.", { "{t} is already used for: {x}. Press it again to take it, or choose another one.", "{t} sert déjà à : {x}. Appuie encore dessus pour la lui prendre, ou choisis-en une autre.", "{t} ya se usa para: {x}. Púlsala otra vez para quitársela, o elige otra.", "{t} wird schon benutzt für: {x}. Zum Übernehmen nochmal drücken oder eine andere wählen.", "{t} è già usato per: {x}. Premi di nuovo per prenderlo, o scegline un altro.", "{t} já é usado para: {x}. Prime outra vez para ficar com ele, ou escolhe outro.", "{t} jest już używany do: {x}. Naciśnij ponownie, aby go przejąć, albo wybierz inny.", "{t} wordt al gebruikt voor: {x}. Druk nogmaals om hem over te nemen, of kies een andere.", "{t} уже используется для: {x}. Нажми ещё раз, чтобы забрать, или выбери другую.", "{t}はすでに「{x}」で使われています。もう一度押すとこちらに移し、別のボタンも選べます。", "{t}은(는) 이미 {x}에 쓰입니다. 다시 누르면 가져오고, 다른 것을 골라도 됩니다.", "{t} 已用于：{x}。再按一次即可占用，或选择其他按键。", "{t} 已用於：{x}。再按一次即可占用，或選擇其他按鍵。" } },
    { "C’est enregistré.", { "Saved.", "C’est enregistré.", "Guardado.", "Gespeichert.", "Salvato.", "Guardado.", "Zapisano.", "Opgeslagen.", "Сохранено.", "保存しました。", "저장했습니다.", "已保存。", "已儲存。" } },
    { "Pas enregistré : le fichier des touches ne s’écrit pas.", { "Not saved: the key file could not be written.", "Pas enregistré : le fichier des touches ne s’écrit pas.", "No guardado: no se pudo escribir el archivo de teclas.", "Nicht gespeichert: Die Tastendatei konnte nicht geschrieben werden.", "Non salvato: impossibile scrivere il file dei tasti.", "Não guardado: não foi possível escrever o ficheiro de teclas.", "Nie zapisano: nie udało się zapisać pliku klawiszy.", "Niet opgeslagen: het toetsenbestand kon niet worden geschreven.", "Не сохранено: не удалось записать файл кнопок.", "保存できません：ボタン設定ファイルに書き込めませんでした。", "저장 실패: 버튼 설정 파일을 쓸 수 없습니다.", "未保存：无法写入按键文件。", "未儲存：無法寫入按鍵檔案。" } },
    { "Rien n’a changé.", { "Nothing changed.", "Rien n’a changé.", "No ha cambiado nada.", "Nichts geändert.", "Nessuna modifica.", "Nada mudou.", "Nic się nie zmieniło.", "Er is niets veranderd.", "Ничего не изменилось.", "変更はありません。", "바뀐 것이 없습니다.", "没有更改。", "沒有變更。" } },
    { "Branche une manette d’abord.", { "Connect a controller first.", "Branche une manette d’abord.", "Conecta un mando primero.", "Schließe zuerst einen Controller an.", "Collega prima un controller.", "Liga primeiro um comando.", "Najpierw podłącz kontroler.", "Sluit eerst een controller aan.", "Сначала подключи геймпад.", "先にコントローラーを接続してください。", "먼저 컨트롤러를 연결하세요.", "请先连接手柄。", "請先連接手把。" } },
    { "Croix", { "Cross", "Croix", "Cruz", "Kreuz", "Croce", "Cruz", "Krzyżyk", "Kruisje", "Крестик", "バツ", "엑스", "叉", "叉" } },
    { "Rond", { "Circle", "Rond", "Círculo", "Kreis", "Cerchio", "Círculo", "Kółko", "Rondje", "Круг", "マル", "동그라미", "圆圈", "圓圈" } },
    { "Carré", { "Square", "Carré", "Cuadrado", "Quadrat", "Quadrato", "Quadrado", "Kwadrat", "Vierkantje", "Квадрат", "シカク", "네모", "方块", "方塊" } },
    { "Triangle", { "Triangle", "Triangle", "Triángulo", "Dreieck", "Triangolo", "Triângulo", "Trójkąt", "Driehoekje", "Треугольник", "サンカク", "세모", "三角", "三角" } },
    { "Croix haut", { "D-pad up", "Croix haut", "Cruceta arriba", "Steuerkreuz hoch", "Croce su", "Direcional cima", "Krzyżak w górę", "D-pad omhoog", "Крестовина вверх", "方向キー上", "방향키 위", "方向键上", "方向鍵上" } },
    { "Croix bas", { "D-pad down", "Croix bas", "Cruceta abajo", "Steuerkreuz runter", "Croce giù", "Direcional baixo", "Krzyżak w dół", "D-pad omlaag", "Крестовина вниз", "方向キー下", "방향키 아래", "方向键下", "方向鍵下" } },
    { "Croix gauche", { "D-pad left", "Croix gauche", "Cruceta izquierda", "Steuerkreuz links", "Croce sinistra", "Direcional esquerda", "Krzyżak w lewo", "D-pad links", "Крестовина влево", "方向キー左", "방향키 왼쪽", "方向键左", "方向鍵左" } },
    { "Croix droite", { "D-pad right", "Croix droite", "Cruceta derecha", "Steuerkreuz rechts", "Croce destra", "Direcional direita", "Krzyżak w prawo", "D-pad rechts", "Крестовина вправо", "方向キー右", "방향키 오른쪽", "方向键右", "方向鍵右" } },
    { "Espace", { "Space", "Espace", "Espacio", "Leertaste", "Spazio", "Espaço", "Spacja", "Spatie", "Пробел", "スペース", "스페이스", "空格", "空白鍵" } },
    { "Flèche haut", { "Up arrow", "Flèche haut", "Flecha arriba", "Pfeil hoch", "Freccia su", "Seta cima", "Strzałka w górę", "Pijl omhoog", "Стрелка вверх", "↑キー", "위 화살표", "上方向键", "上方向鍵" } },
    { "Flèche bas", { "Down arrow", "Flèche bas", "Flecha abajo", "Pfeil runter", "Freccia giù", "Seta baixo", "Strzałka w dół", "Pijl omlaag", "Стрелка вниз", "↓キー", "아래 화살표", "下方向键", "下方向鍵" } },
    { "Flèche gauche", { "Left arrow", "Flèche gauche", "Flecha izquierda", "Pfeil links", "Freccia sinistra", "Seta esquerda", "Strzałka w lewo", "Pijl links", "Стрелка влево", "←キー", "왼쪽 화살표", "左方向键", "左方向鍵" } },
    { "Flèche droite", { "Right arrow", "Flèche droite", "Flecha derecha", "Pfeil rechts", "Freccia destra", "Seta direita", "Strzałka w prawo", "Pijl rechts", "Стрелка вправо", "→キー", "오른쪽 화살표", "右方向键", "右方向鍵" } },
};

inline const char* Lookup(const char* key, int lang) {
    if (!key) return "";
    if (lang < 0 || lang >= kLangCount) lang = 0;
    static const auto map = [] {
        std::unordered_map<std::string_view, const Entry*> m;
        m.reserve(std::size(kTable));
        for (const auto& e : kTable) m.emplace(e.key, &e);
        return m;
    }();
    if (const auto it = map.find(key); it != map.end()) {
        if (it->second->tr[lang] && *it->second->tr[lang]) return it->second->tr[lang];
        if (it->second->tr[0] && *it->second->tr[0]) return it->second->tr[0];
    }
    return nullptr;
}

template <typename Builder>
inline void AddAllGlyphs(Builder& builder) {
    for (const char* name : kLangNames) builder.AddText(name);
    for (const auto& e : kTable) {
        for (int i = 0; i < kLangCount; ++i) {
            if (e.tr[i]) builder.AddText(e.tr[i]);
        }
    }
}

} // namespace MenuI18n
