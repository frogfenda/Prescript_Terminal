// All frames, including the held final emblem, use these same SVG primitives.
// No bitmap references, clipping masks, nonuniform scales or alternate end image.
window.createBootVector = function (svg) {
    const byId = id => svg.querySelector('#' + id);
    const clamp = x => Math.max(0, Math.min(1, x));
    const phase = (t, a, b) => clamp((t - a) / (b - a));
    const ease = x => x * x * x * (x * (x * 6 - 15) + 10);
    const opacity = (node, value) => node.setAttribute('opacity', value.toFixed(5));
    const traces = [...svg.querySelectorAll('[data-trace]')].map(node => ({
        node, kind: node.getAttribute('data-trace'), length: node.getTotalLength()
    }));
    const petals = [...svg.querySelectorAll('.petal')];
    const glyphs = {
        A:[14,17,17,31,17,17,17], C:[14,17,16,16,16,17,14], D:[30,17,17,17,17,17,30],
        E:[31,16,16,30,16,16,31], F:[31,16,16,30,16,16,16], H:[17,17,17,31,17,17,17],
        I:[14,4,4,4,4,4,14], L:[16,16,16,16,16,16,31], M:[17,27,21,21,17,17,17],
        N:[17,25,25,21,19,19,17], O:[14,17,17,17,17,17,14], P:[30,17,17,30,16,16,16],
        R:[30,17,17,30,20,18,17], S:[15,16,16,14,1,1,30], T:[31,4,4,4,4,4,4],
        W:[17,17,17,21,21,27,17], X:[17,17,10,4,10,17,17], Y:[17,17,10,4,4,4,4]
    };
    let lettering = '';
    for (const [text,left,top] of [['PRESCRIPT',36,62],['TERMINAL',40,77],['THE INDEX',309,62],['WILL OF THE CITY',287,77]]) {
        [...text].forEach((letter,index) => (glyphs[letter] || []).forEach((bits,y) => {
            for (let x=0;x<5;x++) if (bits & (16>>x)) lettering += `M${left+index*7+x} ${top+y}h1v1h-1Z`;
        }));
    }
    byId('caption-letters').setAttribute('d',lettering);
    function render(t, close) {
        const finishing = ease(clamp(close));
        const drawMoon = ease(phase(t,.18,1.26));
        const drawHand = ease(phase(t,.70,1.76));
        const detail = ease(phase(t,1.10,1.90));
        for (const item of traces) {
            const progress = item.kind === 'moon' ? drawMoon : item.kind === 'hand' ? drawHand : detail;
            item.node.setAttribute('stroke-dasharray',`${(item.length*progress).toFixed(4)} ${item.length+2}`);
            opacity(item.node,progress>0 ? 1 : 0);
        }
        opacity(byId('moon'),ease(phase(t,.18,.48)));
        opacity(byId('hand-fill'),ease(phase(t,.72,1.32)));
        petals.forEach((node,index) => {
            const p = ease(phase(t,1.20+index*.045,1.94+index*.045));
            const angle = Number(node.getAttribute('data-angle'));
            const scale = .66 + .34*p;
            node.setAttribute('transform',`rotate(${angle+7*(1-p)}) scale(${scale})`);
            opacity(node,p);
        });
        opacity(byId('flower-center'),ease(phase(t,1.60,2.10)));
        const threadGain = ease(phase(t,.02,.38))*(1-ease(phase(t,1.05,1.88)));
        const reach = ease(phase(t,.04,.92));
        const sway = 21*(1-ease(phase(t,.22,1.50)));
        const travel = ease(phase(t,0,1.5))*3.8;
        const a = Math.sin(travel)*sway, b=Math.cos(travel)*sway;
        const left = byId('thread-left'), right=byId('thread-right');
        left.setAttribute('d',`M5 72 C75 ${72-a} 143 ${72+b} 216 71`);
        right.setAttribute('d',`M423 72 C353 ${72+a} 287 ${72-b} 216 71`);
        for (const node of [left,right]) {
            const length=node.getTotalLength();
            node.setAttribute('stroke-dasharray',`${length*reach} ${length+2}`);
        }
        opacity(byId('threads'),threadGain*.80);
        const sealTime=phase(t,1.65,2.14);
        const point=byId('moon-a').getPointAtLength(traces[0].length*ease(sealTime));
        byId('seal-dot').setAttribute('cx',point.x);
        byId('seal-dot').setAttribute('cy',point.y);
        opacity(byId('seal'),Math.sin(Math.PI*sealTime)**2*.60);
        opacity(byId('captions'),ease(phase(t,1.36,2.12))*(1-finishing)*.70);
    }
    return {render};
};
